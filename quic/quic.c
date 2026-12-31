/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * The Initial Developer of the Original Code and related documentation
 * is America Online, Inc. Portions created by AOL are Copyright (C) 1999
 * America Online, Inc. All Rights Reserved.
 *
 * Copyright (C) 2025 Gustaf Neumann
 */

/*
 *======================================================================
 * quic.c - HTTP/3 driver for NaviServer over OpenSSL QUIC + nghttp3
 *======================================================================
 *
 *
 * Purpose
 * -------
 * Implements the NaviServer "quic" driver to serve HTTP/3 over QUIC,
 * using OpenSSL's QUIC APIs together with nghttp3. It wires the driver
 * into NaviServer's I/O pipeline and provides the module entry points.
 *
 * Responsibilities
 * ----------------
 * - Module/bootstrap:
 *    * Register UDP/QUIC transport and driver callbacks (Listen, Accept,
 *      Recv, Send, Keep, Close, ConnInfo, driver thread).
 *    * Initialize server SSL_CTX with the QUIC server method.
 * - Event loop:
 *    * Run the QUIC driver thread which polls SSL* objects, calls
 *      SSL_handle_events(), accepts QUIC connections/streams, and
 *      schedules read/write work.
 * - Pollset management:
 *    * Track connections/streams, maintain event masks, ensure capacity,
 *      and sweep dead entries.
 * - QUIC transport:
 *    * Drive the handshake, manage server-initiated uni streams
 *      (control/QPACK), extract peer addresses, and handle shutdown.
 * - HTTP/3 (nghttp3):
 *    * Provide allocator hooks and callbacks (e.g., recv_settings,
 *      begin_headers, on_end_stream, on_acked_stream_data), and submit/
 *      resume streams for header/body transmission.
 * - Shared/resume integration:
 *    * Drain a per-connection "resume ring" (SharedState) to coalesce
 *      runnable SIDs and issue nghttp3_conn_resume_stream() nudges.
 *
 * Configuration & Requirements
 * ----------------------------
 * - Load the module in the NaviServer config (ns_section ... ns_param
 *   quic quic.so), and provide TLS credentials suitable for QUIC.
 * - Requires OpenSSL with QUIC support and a compatible nghttp3 version.
 *
 * High-level Structure
 * --------------------
 * - Type/constant definitions for connection/stream contexts and enums.
 * - OpenSSL helpers and diagnostics (message callback, stringifiers).
 * - QUIC transport helpers (handshake, uni-streams, shutdown).
 * - HTTP/3 scheduling & write step, including resume-ring draining.
 * - Pollset management utilities and diagnostics.
 * - NaviServer driver interface glue (Send/Recv/Keep/Close/ConnInfo).
 *
 * References
 * ----------
 * - QUIC in OpenSSL: https://www.openssl.org/docs/man3.2/man7/ossl-guide-quic.html
 * - nghttp3 types/callbacks: https://nghttp2.org/nghttp3/
 */


/*
 *
 * Usage:
 *
 *   Configure in the NaviServer config file:
 *
 *   ###############################################
 *      ns_section ns/servers/$server/modules {
 *          ns_param quic quic.so
 *      }
 *
 *      ns_section    ns/servers/$server/module/quic {
 *          ns_param https ns/module/https
 *      }
 *   ###############################################
 *
 *
 */

#include "../include/ns.h"
#include "../nsd/nsd.h"

#define NS_ENABLE_THREAD_AFFINITY 1
#include "thread-affinity.h"

#ifdef NS_DRIVER_MEM_STATS
# define QUIC_MEM_STATS 1
#endif


NS_EXTERN const int Ns_ModuleVersion;
NS_EXPORT const int Ns_ModuleVersion = 1;

NS_EXPORT Ns_ModuleInitProc Ns_ModuleInit;
NS_EXPORT Ns_ModuleInfoProc Ns_ModuleGetInfo;

/*
 * Provide module build and ABI information for runtime introspection.
 */
NS_EXPORT void
Ns_ModuleGetInfo(Ns_ModuleInfo *infoPtr)
{
    Ns_ModuleInfoInit(infoPtr, NS_MODULE_INFO_VERSION,
                      "quic",
                      PACKAGE_VERSION,
                      PACKAGE_TAG,
                      "network-driver",
                      1u);
}

Ns_LogSeverity Ns_LogQuicDebug;

#if defined(HAVE_NGHTTP3) && defined(HAVE_OPENSSL_EVP_H)
# include <openssl/ssl.h>
# include <openssl/err.h>
# include "../nsd/nsopenssl.h"
#endif

#if defined(HAVE_NGHTTP3) && defined(HAVE_OPENSSL_EVP_H) && defined(HAVE_OPENSSL_4_0_2)

# include "shared.h"
# include <nghttp3/nghttp3.h>

# if NGHTTP3_VERSION_NUM < 0x010800
#  error "nghttp3 version 1.8.0 or newer are required for the used HTTP/3 APIs"
# endif

# define WRITE_STEP_MAX_VEC 8

# define OSSL_TRY(call)                                          \
    do {                                                        \
        unsigned long _e; ERR_clear_error();                    \
        (void)(call);                                           \
        _e = ERR_peek_error();                                  \
        if (_e) {                                               \
            const char *reason = ERR_reason_error_string(_e);   \
            Ns_Log(Warning, "OpenSSL after %s: %s", #call,      \
                   reason ? reason : "(no reason)");            \
        }                                                       \
    } while (0)

# define ERRNO_WOULDBLOCK(e) ((e) == EAGAIN || (EAGAIN != EWOULDBLOCK && (e) == EWOULDBLOCK))

# ifdef QUIC_MEM_STATS
typedef struct QuicMemCounters {
    uint64_t ssl_conn_new;
    uint64_t ssl_conn_free;
    uint64_t ssl_stream_new;
    uint64_t ssl_stream_free;
    uint64_t accept_stream;
    uint64_t add_stream;

    uint64_t connctx_new;
    uint64_t connctx_free;
    uint64_t streamctx_new;
    uint64_t streamctx_free;

    uint64_t stream_mark_dead;
    uint64_t conn_mark_dead;
    uint64_t conn_queued_for_ssl_free;

    uint64_t stream_mark_dead_bidi_req;
    uint64_t stream_mark_dead_control;
    uint64_t stream_mark_dead_qpack_encoder;
    uint64_t stream_mark_dead_qpack_decoder;
    uint64_t stream_mark_dead_client_uni;
    uint64_t stream_mark_dead_unknown;
    uint64_t stream_mark_dead_other;

    uint64_t ssl_conn_free_call;
    uint64_t ssl_stream_free_call;
    uint64_t ssl_other_free_call;

    uint64_t ssl_stream_free_call_bidi_req;
    uint64_t ssl_stream_free_call_control;
    uint64_t ssl_stream_free_call_qpack_encoder;
    uint64_t ssl_stream_free_call_qpack_decoder;
    uint64_t ssl_stream_free_call_client_uni;
    uint64_t ssl_stream_free_call_unknown;

    uint64_t h3conn_new;
    uint64_t h3conn_free;

    uint64_t nssock_accept;
    uint64_t nssock_release;
} QuicMemCounters;

typedef struct QuicMemStats {
    Ns_Mutex       lock;
    QuicMemCounters counters;
} QuicMemStats;
static QuicMemStats quicMemStats;

NS_EXTERN void NsSharedCounterStatsLog(uint64_t iter);

static void
QuicMemStatsIncr(uint64_t *counterPtr)
{
    Ns_MutexLock(&quicMemStats.lock);
    (*counterPtr)++;
    Ns_MutexUnlock(&quicMemStats.lock);
}
static void
QuicMemStatsLog(uint64_t iter)
{
    QuicMemCounters snapshot;

    Ns_MutexLock(&quicMemStats.lock);
    snapshot = quicMemStats.counters;
    Ns_MutexUnlock(&quicMemStats.lock);

    Ns_Log(Notice,
           "[%lld] H3 lifecycle:"
           " connctx %llu/%llu active %lld,"
           " streamctx %llu/%llu active %lld,"
           " SSL conn %llu/%llu active %lld,"
           " SSL stream %llu/%llu active %lld,"
           " h3conn %llu/%llu active %lld,"
           " NsSock %llu/%llu active %lld"
           " stream_mark_dead %llu conn_mark_dead %llu conn_queued_for_ssl_free %llu"
           " ssl_conn_free_call %llu ssl_stream_free_call %llu ssl_other_free_call %llu"
           " accept_stream %llu add_stream %llu"
           " stream_mark_dead_bidi_req %llu"
           " stream_mark_dead_control %llu"
           " stream_mark_dead_qpack_encoder %llu"
           " stream_mark_dead_qpack_decoder %llu"
           " stream_mark_dead_client_uni %llu"
           " stream_mark_dead_unknown %llu"
           " stream_mark_dead_other %llu"

           " ssl_stream_free_call_bidi_req %llu"
           " ssl_stream_free_call_control %llu"
           " ssl_stream_free_call_qpack_encoder %llu"
           " ssl_stream_free_call_qpack_decoder %llu"
           " ssl_stream_free_call_client_uni %llu"
           " ssl_stream_free_call_unknown %llu"

           , iter,
           (unsigned long long)snapshot.connctx_new,
           (unsigned long long)snapshot.connctx_free,
           (long long)(snapshot.connctx_new - snapshot.connctx_free),

           (unsigned long long)snapshot.streamctx_new,
           (unsigned long long)snapshot.streamctx_free,
           (long long)(snapshot.streamctx_new - snapshot.streamctx_free),

           (unsigned long long)snapshot.ssl_conn_new,
           (unsigned long long)snapshot.ssl_conn_free,
           (long long)(snapshot.ssl_conn_new - snapshot.ssl_conn_free),

           (unsigned long long)snapshot.ssl_stream_new,
           (unsigned long long)snapshot.ssl_stream_free,
           (long long)(snapshot.ssl_stream_new - snapshot.ssl_stream_free),

           (unsigned long long)snapshot.h3conn_new,
           (unsigned long long)snapshot.h3conn_free,
           (long long)(snapshot.h3conn_new - snapshot.h3conn_free),

           (unsigned long long)snapshot.nssock_accept,
           (unsigned long long)snapshot.nssock_release,
           (long long)(snapshot.nssock_accept - snapshot.nssock_release),

           (unsigned long long)snapshot.stream_mark_dead,
           (unsigned long long)snapshot.conn_mark_dead,
           (unsigned long long)snapshot.conn_queued_for_ssl_free,

           (unsigned long long)snapshot.ssl_conn_free_call,
           (unsigned long long)snapshot.ssl_stream_free_call,
           (unsigned long long)snapshot.ssl_other_free_call,

           (unsigned long long)snapshot.accept_stream,
           (unsigned long long)snapshot.add_stream,

           (unsigned long long)snapshot.stream_mark_dead_bidi_req,
           (unsigned long long)snapshot.stream_mark_dead_control,
           (unsigned long long)snapshot.stream_mark_dead_qpack_encoder,
           (unsigned long long)snapshot.stream_mark_dead_qpack_decoder,
           (unsigned long long)snapshot.stream_mark_dead_client_uni,
           (unsigned long long)snapshot.stream_mark_dead_unknown,
           (unsigned long long)snapshot.stream_mark_dead_other,

           (unsigned long long)snapshot.ssl_stream_free_call_bidi_req,
           (unsigned long long)snapshot.ssl_stream_free_call_control,
           (unsigned long long)snapshot.ssl_stream_free_call_qpack_encoder,
           (unsigned long long)snapshot.ssl_stream_free_call_qpack_decoder,
           (unsigned long long)snapshot.ssl_stream_free_call_client_uni,
           (unsigned long long)snapshot.ssl_stream_free_call_unknown
           );
}
# else
#  define QuicMemStatsIncr(c)
# endif

/*
 * Local structs and typedefs
 */

# define H3_NO_PROGRESS_LIMIT  100000u
# define H3_NO_PROGRESS_DUMP_MAX 16u

typedef struct H3NoProgressWatch {
    uint64_t iterations;
    bool     reported;
} H3NoProgressWatch;

static inline void
QuicNoteProgress(NsTLSConfig *dc)
{
    /*
     * Advance the best-effort diagnostic generation when selected
     * QUIC-thread operations make observable progress. Instrumentation
     * is intentionally not exhaustive: an unchanged generation does not
     * prove that neither OpenSSL nor nghttp3 changed internal state.
     *
     * All current call sites are owned by the QUIC driver thread, so this
     * diagnostic counter does not require atomic operations.
     */
    dc->u.h3.progress_epoch++;
}

/* io_state bits */
#define H3_IO_RX_FIN         0x01u /* peer finished read side */
#define H3_IO_TX_FIN         0x02u /* we concluded write side */
#define H3_IO_RESET          0x04u /* stream reset/error (either side) */
#define H3_IO_REQ_READY      0x10u /* ready to dispatch (set in callbacks) -> maybe -> StreamCtx or h3ssl or some ReqCtxxs */
#define H3_IO_REQ_DISPATCHED 0x20u /* already dispatched  -> maybe -> StreamCtx or h3ssl or some ReqCtxxs */

#define H3_IO_STATE(sc)       StreamCtxIoState(sc)
#define H3_IO_HAS(sc, m)      ((H3_IO_STATE(sc) & (m)) != 0u)
#define H3_IO_SET(sc, m)      StreamCtxIoSet((sc), (m))
#define H3_IO_CLEAR(sc, m)    StreamCtxIoClear((sc), (m))

#define H3_RX_CLOSED(sc)      H3_IO_HAS((sc), H3_IO_RX_FIN | H3_IO_RESET)
#define H3_TX_CLOSED(sc)      H3_IO_HAS((sc), H3_IO_TX_FIN | H3_IO_RESET)
#define H3_BOTH_CLOSED(sc)    StreamCtxBothClosed((sc))
#define H3_TX_WRITABLE(sc)    (!H3_TX_CLOSED(sc))


#define MAXURL        255
#define MAX_SEND_HDRS  64

#define H3_CONN_ERR_MASK   (SSL_POLL_EVENT_EC | SSL_POLL_EVENT_ECD | SSL_POLL_EVENT_ER | SSL_POLL_EVENT_EW)
#define H3_STREAM_ERR_MASK (SSL_POLL_EVENT_ER | SSL_POLL_EVENT_EW)

typedef enum {
    H3_STEP_WROTE,       // we pushed at least one frame into the QUIC stack
    H3_STEP_NEED_EVENT,  // flow‐control, need SSL/TLS events
    H3_STEP_DONE         // nothing left in nghttp3 to send right now
} h3step_t;

typedef enum { TX_IDLE, TX_HDR_ACCUM, TX_HDR_DONE, TX_BODY } tx_state_t;

typedef enum {
    DRAIN_NONE,        // no bytes read, no state change
    DRAIN_PROGRESS,    // consumed bytes / callbacks fired
    DRAIN_EOF,         // peer finished read side (FIN) and rx empty
    DRAIN_CLOSED,      // stream is now closed/removed
    DRAIN_ERROR        // fatal error on this stream
} H3DrainResultCode;


typedef enum {
    FEED_OK_PROGRESS,
    FEED_OK_BLOCKED,     /* rv==0 */
    FEED_EOF,            /* FIN delivered (or scheduled) */
    FEED_ERR
} H3FeedResultCode;


/* Flags the helper returns so the call site can set did_progress, etc. */
typedef enum {
    H3_DISCARD_NONE      = 0,
    H3_DISCARD_ADVANCED  = 1u << 0,  /* advanced nghttp3 offsets > 0 */
    H3_DISCARD_FIN       = 1u << 1   /* applied FIN at nghttp3 (and set sc->TX_FIN if present) */
} H3DiscardState;

typedef enum {
    H3_KIND_UNKNOWN = 0,
    H3_KIND_BIDI_REQ,          // client-initiated bidi request
    H3_KIND_CTRL,              // our control stream
    H3_KIND_QPACK_ENCODER,     // our QPACK encoder (write-only)
    H3_KIND_QPACK_DECODER,     // our QPACK decoder (read-only)
    H3_KIND_CLIENT_UNI         // client uni streams, no need to differentiate
} H3StreamKind;


typedef uint64_t (PollsetMaskProc)(uint64_t);

typedef struct {
    int               is_h3;
    struct StreamCtx *sc;
    SSL              *ssl;
} QuicSockCtx;

struct h3ssl {
    SSL   *conn;         /* Main QUIC+TLS connection. */

    /* Server-initiated unidirectional HTTP/3 streams. */
    SSL   *cstream;      /* Control stream carrying SETTINGS. */
    SSL   *pstream;      /* QPACK encoder stream. */
    SSL   *rstream;      /* QPACK decoder stream. */

    uint64_t cstream_id;
    uint64_t pstream_id;
    uint64_t rstream_id;
};

typedef struct ConnCtx {
    nghttp3_conn   *h3conn;
    SSL            *listener_ssl;
    struct h3ssl    h3ssl;
    NsTLSConfig    *dc;
    size_t          pidx;
    NS_TA_DECLARE(affinity)   /* owned by the H3/QUIC thread */

    Tcl_HashTable   streams;                   /* key = (long)sid */
    bool            handshake_done;            /* handshake completed */
    bool            settings_unblock_pending;  /* post-callback request-stream rearming needed */
    bool            settings_seen;             /* peer SETTINGS frame processed */
    bool            wants_write;               /* owned by the QUIC thread */
    bool            expecting_send;            /* set when request dispatched to app */
    bool            preserve_response;         /* sticky: dispatched a request or queued a response */
    bool            shutdown_rejected_incomplete; /* shutdown rejected an incomplete request */
    bool            conn_closed;
    bool            shutdownReported;          /* Shutdown diagnostic already emitted. */
    int             last_sd; // intermediate, for debuggung in ossl_conn_maybe_log_first_shutdown
    SharedState     shared;  // stable pointer

    int             connection_state;    // 0=active, 1=closing, 2=closed

    // Client-initiated (peer) unis we read from:
    SSL           *client_control_ssl;
    SSL           *client_qpack_enc_ssl;
    SSL           *client_qpack_dec_ssl;
    uint64_t       client_control_sid;
    uint64_t       client_qpack_enc_sid;
    uint64_t       client_qpack_dec_sid;

    uint64_t       client_max_bidi_streams;   // maximum number of client-bidi streams we've told nghttp3
    uint64_t       client_max_field_section_size; /* 0 means "unknown yet" */
} ConnCtx;


typedef struct StreamCtx {
    SSL         *ssl;
    ConnCtx     *cc;
    uint64_t     quic_sid;     /* the stream ID reported by the QUIC/transport stack */
    int64_t      h3_sid;       /* the stream ID as seen by the HTTP/3 library */
    Ns_Sock     *nsSock;
    size_t       pidx;
    Ns_Mutex     lock;         /* protects selected cross-thread StreamCtx state */
    bool         wants_write;  /* owned by the QUIC thread */

    /*
     * Last rejected application write. Owned by the QUIC thread and used
     * only for no-progress diagnostics.
     */
    size_t       write_want_remaining;
    uint64_t     write_want_count;
    bool         transport_blocked; /* owned by the QUIC thread */

    /*
     * Stream lifecycle flags. Mutated by the QUIC thread and inspected by
     * producer/connection threads; access only through the atomic helpers.
     * The flags do not publish unrelated stream state. Relaxed ordering is
     * sufficient.
     */
    Ns_AtomicUint32 io_state;

    H3StreamKind kind;
    bool         waiting_for_settings; /* read interest parked pending peer SETTINGS */
    bool         seen_io;
    bool         eof_seen;     /* eof detected from data, prevents re-draining */
    bool         type_consumed;
    bool         ignore_uni;
    bool         message_error_pending; /* nghttp3 requested a reset during input */
    bool         tx_served_this_step;  /* used to avoid double submissions from the my_read_data */
    bool         response_allow_body;
    bool         response_has_non_zero_content_length;
    uint64_t     uni_type;

    /* collected pseudo fields */
    const char  *method;
    const char  *path;
    const char  *authority;
    const char  *scheme;

    bool            saw_host_header; /* case-insensitive detection of Host header */
    Ns_AtomicUint32 hdrs_submitted;  /* nghttp3_conn_submit_response() done */

    /* receive buffer */
    uint8_t *rx_hold;        /* fixed-capacity wire buffer */
    size_t   rx_cap;         /* capacity of rx_hold (e.g., 8192 or 16384) */
    size_t   rx_len;         /* bytes valid in rx_hold */
    size_t   rx_off;         /* next unread offset in rx_hold */
    bool     rx_fin_pending; /* deliver FIN when rx_hold is empty */
    size_t   rx_emitted_in_pass;  /* used to avoid double receives via on_recv_data */

    /* Response body delivery and synchronized producer state. */
    nghttp3_data_reader data_reader;
    SharedStream        sh;

    bool          flow_blocked;
    Tcl_DString   resp_nv_store;   /* backing store for copied names/values */
    nghttp3_nv   *resp_nv;         /* array pointing into resp_nv_store */
    size_t        resp_nvlen;      /* number of nv pairs */
    tx_state_t    tx_state;
} StreamCtx;

static nghttp3_callbacks h3_callbacks = {0};
static nghttp3_mem h3_mem;
static Ns_Mutex quicDriverInitLock;

/*
 * Local functions defined in this file.
 */

/*
 *----------------------------------------------------------------------
 * OpenSSL helpers
 *----------------------------------------------------------------------
 */
static void        ossl_conn_log_close_info(NsTLSConfig *dc, SSL_CONN_CLOSE_INFO *cciPtr) NS_GNUC_NONNULL(1,2);
static bool        ossl_conn_maybe_log_first_shutdown(ConnCtx *cc, const char* label) NS_GNUC_NONNULL(1,2);
static void        ossl_stream_log_state(NsTLSConfig *dc, SSL *stream, const char *label) NS_GNUC_NONNULL(1,3);
static void        ossl_log_stream_and_conn_states(ConnCtx *cc, SSL *s, SSL *conn, int st_expect, const char *where) NS_GNUC_NONNULL(1,2);
static void        ossl_log_handshake_state(SSL *conn) NS_GNUC_NONNULL(1) NS_GNUC_UNUSED;
static void        ossl_log_error_detail(int err, const char *msg)  NS_GNUC_NONNULL(2) NS_GNUC_UNUSED;

/* OpenSSL String formatters */
static const char *ossl_alert_desc_str(unsigned char d);
static const char *ossl_hs_type_str(unsigned t);
static const char *ossl_content_type_str(int content_type);
static const char *ossl_quic_stream_state_str(int ss);
static const char *ossl_quic_stream_type_str(int ss);

/* OpenSSL Callbacks / exdata */
static void        ossl_msg_cb(int write_p, int UNUSED(version), int content_type,
                               const void *UNUSED(buf), size_t len, SSL *ssl, void *UNUSED(arg)) NS_GNUC_UNUSED;
static void        ossl_cc_exdata_free(void *parent, void *ptr, CRYPTO_EX_DATA *UNUSED(ad),
                                       int UNUSED(idx), long UNUSED(argl), void *UNUSED(argp));
static void        ossl_sc_exdata_free(void *parent, void *ptr, CRYPTO_EX_DATA *UNUSED(ad),
                                       int UNUSED(idx), long UNUSED(argl), void *UNUSED(argp));

/*
 *----------------------------------------------------------------------
 * QUIC transport layer
 *----------------------------------------------------------------------
 */
static int      quic_conn_drive_handshake(NsTLSConfig *dc, SSL *conn) NS_GNUC_NONNULL(1);
static int      quic_conn_finish_handshake(ConnCtx *cc)  NS_GNUC_NONNULL(1);

static void     quic_conn_enter_shutdown(ConnCtx *cc, const char *why, uint64_t errorCode) NS_GNUC_NONNULL(1);
static bool     quic_conn_has_live_requests(ConnCtx *cc) NS_GNUC_NONNULL(1);
static bool     quic_conn_can_be_freed(SSL *conn, uint64_t revents, ConnCtx *cc) NS_GNUC_NONNULL(1,3);
static bool     quic_conn_set_sockaddr(SSL *ssl, struct sockaddr *saPtr, socklen_t *saLen) NS_GNUC_NONNULL(1,2,3);
static int      quic_conn_open_server_uni_streams(ConnCtx *cc, struct h3ssl *h3ssl, char **errorPtr) NS_GNUC_NONNULL(1,2,3);
static void     quic_stream_accepted_null(ConnCtx *cc) NS_GNUC_NONNULL(1);
static bool     quic_stream_keeps_conn_alive(StreamCtx *sc) NS_GNUC_NONNULL(1);
static bool     quic_conn_stream_map_empty(ConnCtx *cc);
static bool     quic_conn_can_be_freed_postloop(SSL *conn, ConnCtx *cc) NS_GNUC_NONNULL(1,2);

/* QUIC Utilities */
static void     quic_udp_set_rcvbuf(int fd, size_t rcvbuf_bytes);
static void     quic_udp_set_sndbuf(int fd, size_t sndbuf_bytes);
static size_t   quic_varint_len(uint8_t b0);
static uint64_t quic_varint_decode(const uint8_t *p, size_t n) NS_GNUC_NONNULL(1);
static SSL*     quic_sid_to_stream(ConnCtx *cc, uint64_t sid) NS_GNUC_NONNULL(1);
static void     quic_conn_clear_stream_cache(ConnCtx *cc, const SSL *stream) NS_GNUC_NONNULL(1,2);

/* QUIC Event handling & dispatch */
static void     quic_conn_handle_ic(SSL *listener_ssl, Driver *drvPtr) NS_GNUC_NONNULL(1,2);
static bool     quic_conn_handle_e(ConnCtx *cc, SSL *conn, uint64_t revents) NS_GNUC_NONNULL(1,2);
static bool     quic_stream_handle_e(ConnCtx *cc, SSL *stream, uint64_t sid,
                                     uint64_t revents, uint64_t current_mask) NS_GNUC_NONNULL(1,2);
static bool     quic_stream_handle_r(ConnCtx *cc, SSL *stream) NS_GNUC_NONNULL(1,2);

/* QUIC Event diagnostics / string formatters */
static char    *DStringAppendSslPollEventFlags(Tcl_DString *dsPtr, uint64_t flags) NS_GNUC_NONNULL(1) NS_GNUC_UNUSED;


/*
 *----------------------------------------------------------------------
 * HTTP/3 connection-level scheduling
 *----------------------------------------------------------------------
 */
static bool     h3_conn_write_step(ConnCtx *cc) NS_GNUC_NONNULL(1);
static bool     h3_conn_has_pending_work(ConnCtx *cc) NS_GNUC_NONNULL(1);
static bool     h3_conn_has_active_producer(ConnCtx *cc) NS_GNUC_NONNULL(1);
static void     h3_conn_clear_wants_write_if_idle(ConnCtx *cc) NS_GNUC_NONNULL(1);
static void     h3_conn_mark_wants_write(ConnCtx *cc, StreamCtx *sc, const char *why) NS_GNUC_NONNULL(1,2);
static void     h3_conn_mark_closing(ConnCtx *cc) NS_GNUC_NONNULL(1);
static void     h3_conn_maybe_raise_client_bidi_credit(ConnCtx *cc, uint64_t sid) NS_GNUC_NONNULL(1);
static bool     h3_conn_unblock_settings_waiters(ConnCtx *cc) NS_GNUC_NONNULL(1);
static bool     h3_conn_dispatch_ready_requests(ConnCtx *cc) NS_GNUC_NONNULL(1);

/* H3 headers */
static Ns_HeadersEncodeProc h3_stream_build_resp_headers;
static bool     h3_headers_is_invalid_response_field(const char *name, size_t nlen, const char *val, size_t vlen) NS_GNUC_NONNULL(1,3);
static size_t   h3_headers_field_section_size(const nghttp3_nv *nva, size_t nvlen) NS_GNUC_NONNULL(1);
static int      h3_headers_nv_append(Tcl_DString *store, nghttp3_nv **pnva, size_t *pnvlen, size_t *pnvcap,
                                     const char *name, size_t nlen, const char *val, size_t vlen) NS_GNUC_NONNULL(1,2,3,4,5,7);
static void     h3_headers_log_nv(const StreamCtx *sc, const nghttp3_nv *nva, size_t nvlen, const char *label) NS_GNUC_NONNULL(1,2);

/* H3 data flow */
static nghttp3_ssize     h3_stream_read_h3(StreamCtx *sc, const uint8_t *bytes,
                                           size_t length, int fin) NS_GNUC_NONNULL(1);
static H3FeedResultCode  h3_stream_feed_pending(StreamCtx *sc, uint64_t sid) NS_GNUC_NONNULL(1);
static H3DrainResultCode h3_stream_read_into_hold(StreamCtx *sc, SSL *stream) NS_GNUC_NONNULL(1,2);
static void              h3_stream_advance_and_trim(StreamCtx *sc, int64_t sid, uint8_t *base, size_t nbytes, bool fin_accepted)
    NS_GNUC_NONNULL(1,3);
static H3DiscardState    h3_stream_skip_write_and_trim(ConnCtx *cc, StreamCtx *sc, int64_t h3_sid,
                                                       nghttp3_vec *vecs, int nvec, int fin, const char *reason) NS_GNUC_NONNULL(1);
static nghttp3_ssize     h3_stream_read_data_cb(nghttp3_conn *UNUSED(conn), int64_t stream_id, nghttp3_vec *vecs,
                                                size_t veccnt, uint32_t *flags, void *conn_user_data, void *stream_user_data);

/* H3 submit/resume & lifecycle */
static int               h3_stream_submit_ready_headers(StreamCtx *sc) NS_GNUC_NONNULL(1);
static void              h3_stream_abort_response(StreamCtx *sc, uint64_t errorCode, const char *reason) NS_GNUC_NONNULL(1,3);
static H3DrainResultCode h3_stream_drain(ConnCtx *cc, SSL *stream, uint64_t sid, const char *label) NS_GNUC_NONNULL(1);
static bool              h3_stream_maybe_finalize(StreamCtx *sc, const char *label) NS_GNUC_NONNULL(1,2);
static bool              h3_stream_can_free(const StreamCtx *sc) NS_GNUC_NONNULL(1);
static void              h3_stream_maybe_note_uni_type(StreamCtx *sc, SSL *stream, uint64_t sid) NS_GNUC_NONNULL(1,2);
static void              h3_conn_wake(void *arg) NS_GNUC_NONNULL(1);
static int64_t           h3_stream_id(const StreamCtx *sc) NS_GNUC_NONNULL(1);

/* H3 response body management */
static bool              h3_response_allows_body(int status, const char *method) NS_GNUC_NONNULL(2);

/* H3 diagnostics / stringifiers */
static const char *      H3DrainResultCode_str(H3DrainResultCode dr);
static const char *      H3FeedResultCode_str(H3FeedResultCode fr);
static const char *      H3StreamKind_str(H3StreamKind kind);

/* H3 / nghttp3 stream callbacks */
static int               on_reset_stream(nghttp3_conn *UNUSED(conn), int64_t stream_id,
                                          uint64_t app_error_code, void *conn_user_data,
                                          void *stream_user_data) NS_GNUC_NONNULL(4);

/* H3 / nghttp3 allocator hooks */
static void *            h3_malloc_cb(size_t size, void *UNUSED(user_data));
static void              h3_free_cb(void *ptr, void *UNUSED(user_data));
static void *            h3_calloc_cb(size_t nmemb, size_t size, void *UNUSED(user_data));
static void *            h3_realloc_cb(void *ptr, size_t size, void *UNUSED(user_data));

/*
 *----------------------------------------------------------------------
 * Connection and Stream Contexts
 *----------------------------------------------------------------------
 */
static ConnCtx*        ConnCtxNew(NsTLSConfig *dc, SSL *conn) NS_GNUC_NONNULL(1,2);
static void            ConnCtxFree(ConnCtx *cc) NS_GNUC_NONNULL(1);
static void            ConnCtxFreeH3(ConnCtx *cc)  NS_GNUC_NONNULL(1);
static void            ConnCtxPrintSidTable(ConnCtx *cc) NS_GNUC_NONNULL(1) NS_GNUC_UNUSED;

/* Stream context handling */
static void            StreamCtxInit(StreamCtx *sc) NS_GNUC_NONNULL(1);
static void            StreamCtxFree(StreamCtx *sc) NS_GNUC_NONNULL(1);
static StreamCtx*      StreamCtxFromSock(NsTLSConfig *dc, Ns_Sock *sock) NS_GNUC_NONNULL(1,2);
static Tcl_HashEntry*  StreamCtxLookup(Tcl_HashTable *ht, int64_t sid, int create) NS_GNUC_NONNULL(1);
static StreamCtx*      StreamCtxGet(ConnCtx *cc, int64_t sid, int create) NS_GNUC_NONNULL(1);
static StreamCtx*      StreamCtxRegister(ConnCtx *cc, SSL *s, uint64_t sid, H3StreamKind kind) NS_GNUC_NONNULL(1,2);
static void            StreamCtxUnregister(StreamCtx *sc)  NS_GNUC_NONNULL(1);
static void            StreamCtxRequireRxBuffer(StreamCtx *sc) NS_GNUC_NONNULL(1);
static bool            StreamCtxClaimDispatch(StreamCtx *sc) NS_GNUC_NONNULL(1);
static unsigned int    StreamCtxDeliveryRefs(StreamCtx *sc)  NS_GNUC_NONNULL(1);

/* Stream state handling */
static uint32_t        StreamCtxIoState(const StreamCtx *sc) NS_GNUC_NONNULL(1);
static void            StreamCtxIoSet(StreamCtx *sc, uint32_t bits) NS_GNUC_NONNULL(1);
static void            StreamCtxIoClear(StreamCtx *sc, uint32_t bits) NS_GNUC_NONNULL(1);
static void            StreamCtxIoReset(StreamCtx *sc) NS_GNUC_NONNULL(1);
static bool            StreamCtxBothClosed(const StreamCtx *sc) NS_GNUC_NONNULL(1);

/* Stream properties */
static bool            StreamCtxIsServerUni(const StreamCtx *sc) NS_GNUC_NONNULL(1);
static bool            StreamCtxIsClientUni(const StreamCtx *sc) NS_GNUC_NONNULL(1);
static bool            StreamCtxIsBidi(const StreamCtx *sc) NS_GNUC_NONNULL(1);

/*
 *----------------------------------------------------------------------
 * Pollset management
 *----------------------------------------------------------------------
 */
static void            PollsetInit(NsTLSConfig *dc) NS_GNUC_NONNULL(1);
static void            PollsetFree(NsTLSConfig *dc) NS_GNUC_NONNULL(1);

static inline void     PollsetEnsurePollCapacity(NsTLSConfig *dc) NS_GNUC_NONNULL(1);
static inline size_t   PollsetCount(const NsTLSConfig *dc) NS_GNUC_NONNULL(1);
static void            PollsetPrint(NsTLSConfig *dc, const char *prefix, bool skip)  NS_GNUC_NONNULL(1,2);

static PollsetMaskProc PollsetDefaultConnErrors;
static PollsetMaskProc PollsetDefaultStreamErrors;

static size_t          PollsetAdd(NsTLSConfig *dc, SSL *s, uint64_t events, PollsetMaskProc maskf, const char *label, H3StreamKind kind) NS_GNUC_NONNULL(1,2);
static size_t          PollsetAddConnection(NsTLSConfig *dc, SSL *s, uint64_t events) NS_GNUC_NONNULL(1,2);
static size_t          PollsetAddStream(NsTLSConfig *dc, SSL *s, uint64_t events, H3StreamKind kind) NS_GNUC_NONNULL(1,2);
static StreamCtx*      PollsetAddStreamRegister(ConnCtx *cc, SSL *s, H3StreamKind kind) NS_GNUC_NONNULL(1,2);
static void            PollsetDetachStream(StreamCtx *sc, const char *reason) NS_GNUC_NONNULL(1,2);

static inline size_t   PollsetGetSlot(NsTLSConfig *dc, SSL *s, const StreamCtx *sc) NS_GNUC_NONNULL(1,2);
static uint64_t        PollsetGetEvents(NsTLSConfig *dc, SSL *s, const StreamCtx *sc) NS_GNUC_NONNULL(1,2);
static void            PollsetSetEvents(NsTLSConfig *dc, SSL *s, const StreamCtx *sc, uint64_t events) NS_GNUC_NONNULL(1,2,3) NS_GNUC_UNUSED;
static inline uint64_t PollsetUpdateEvents(NsTLSConfig *dc, SSL *s, const StreamCtx *sc,
                                           uint64_t set_bits, uint64_t clear_bits, const char *label) NS_GNUC_NONNULL(1,2,6);

static inline void     PollsetEnableRead(NsTLSConfig *dc, SSL *s, StreamCtx *sc) NS_GNUC_NONNULL(1,2) NS_GNUC_UNUSED;
static inline void     PollsetDisableRead(NsTLSConfig *dc, SSL *s, const StreamCtx *sc, const char *label) NS_GNUC_NONNULL(1,2);
static inline void     PollsetEnableWrite(NsTLSConfig *dc, SSL *s, StreamCtx *sc, const char *label) NS_GNUC_NONNULL(1,2);
static inline void     PollsetDisableWrite(NsTLSConfig *dc, SSL *s, StreamCtx *sc, const char *label) NS_GNUC_NONNULL(1,2);

static inline void     PollsetUpdateConnPollInterest(ConnCtx *cc) NS_GNUC_NONNULL(1);
static size_t          PollsetHandleListenerEvents(NsTLSConfig *dc, size_t poll_result_count) NS_GNUC_NONNULL(1);
static void            PollsetMarkDead(ConnCtx *cc, SSL *conn, const char *msg) NS_GNUC_NONNULL(1,2);
static void            PollsetSweep(NsTLSConfig *dc, size_t poll_result_count) NS_GNUC_NONNULL(1);
static void            PollsetFreeDeadItems(NsTLSConfig *dc) NS_GNUC_NONNULL(1);
static void            PollsetReapConnection(NsTLSConfig *dc, ConnCtx *cc, const char *reason) NS_GNUC_NONNULL(1,2,3);
static bool            PollsetHasDeferredStreamForConn(const NsTLSConfig *dc, const ConnCtx *cc) NS_GNUC_NONNULL(1,2);

static void            PollsetConsolidate(NsTLSConfig *dc) NS_GNUC_NONNULL(1);


/*
 *----------------------------------------------------------------------
 * NaviServer Interface
 *----------------------------------------------------------------------
 */
static void NsTimeToTimeval(const Ns_Time *src, struct timeval *dst) NS_GNUC_NONNULL(1,2);

static Ns_Set *SockEnsureReqHeaders(StreamCtx *sc) NS_GNUC_NONNULL(1);
static Ns_ReturnCode SockDispatchFinishedRequest(StreamCtx *sc)  NS_GNUC_NONNULL(1);

static void  QuicDriverStartDrain(NsTLSConfig *dc) NS_GNUC_NONNULL(1);
static bool  QuicDriverHasLiveRequests(const NsTLSH3Config *h3) NS_GNUC_NONNULL(1);
static void  QuicDriverForceCloseTime(const Ns_Time *startedPtr, const Ns_Time *deadlinePtr, Ns_Time *forcePtr)
    NS_GNUC_NONNULL(1,2,3);
static int   QuicDriverPoll(Driver *drvPtr, NsTLSH3Config *h3, size_t numitems,
                           const struct timeval *timeoutPtr, size_t *resultPtr)
    NS_GNUC_NONNULL(1,2,4,5);
static bool  QuicDriverFinishShutdown(Driver *drvPtr, NsTLSConfig *dc, TCL_SIZE_T nrBindaddrs,
                                      const Ns_Time *forcePtr, const Ns_Time *deadlinePtr)
    NS_GNUC_NONNULL(1,2,4,5);

static Ns_ThreadProc QuicThread;
static Ns_DriverListenProc Listen;
static Ns_DriverAcceptProc Accept;
static Ns_DriverRecvProc Recv;
static Ns_DriverSendProc Send;
static Ns_DriverSendReadyProc SendReady;
static Ns_DriverSendCancelProc SendCancel;
static Ns_DriverSendWaitProc SendWait;
static Ns_DriverKeepProc Keep;
static Ns_DriverCloseProc Close;
static Ns_DriverConnInfoProc ConnInfo;
static Ns_DriverClientcertInfoProc ClientcertInfo;

/*======================================================================
 * Function Implementations: OpenSSL helpers
 *======================================================================
 */

/*
 *----------------------------------------------------------------------
 *
 * ossl_conn_log_close_info --
 *
 *      Log previously retrieved QUIC connection-close information.
 *      The caller obtains the details via SSL_get_conn_close_info().
 *
 *      Normal transport closes and idle timeouts are logged at
 *      Ns_LogQuicDebug severity, TLS CRYPTO_ERROR alerts at Notice,
 *      and other transport errors at Warning. Messages include the
 *      close origin, error code or TLS alert, and available reason.
 *
 *      Application closes produce only a debug message here; their
 *      details are reported by the caller.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      May emit a diagnostic message. Does not query or modify
 *      OpenSSL connection state or consume the OpenSSL error queue.
 *
 *----------------------------------------------------------------------
 */
static void ossl_conn_log_close_info(NsTLSConfig *dc, SSL_CONN_CLOSE_INFO *cciPtr)
{
    if ((cciPtr->flags & SSL_CONN_CLOSE_FLAG_TRANSPORT) != 0u) {
        uint64_t    ec = cciPtr->error_code;

        if (ec == OSSL_QUIC_LOCAL_ERR_IDLE_TIMEOUT) {
            Ns_Log(Ns_LogQuicDebug,
                   "QUIC close: remote=%d class=QUIC transport "
                   "code=local-idle-timeout reason='%s'",
                   (cciPtr->flags & SSL_CONN_CLOSE_FLAG_LOCAL) == 0u,
                   cciPtr->reason != NULL ? cciPtr->reason : "");

        } else if (ec == OSSL_QUIC_ERR_NO_ERROR) {
            Ns_Log(Ns_LogQuicDebug,
                   "QUIC close: remote=%d class=QUIC transport "
                   "code=0x%llx reason='%s'",
                   !(cciPtr->flags & SSL_CONN_CLOSE_FLAG_LOCAL),
                   (unsigned long long)ec,
                   cciPtr->reason != NULL ? cciPtr->reason : "");

        } else if (ec >= OSSL_QUIC_ERR_CRYPTO_ERR_BEGIN
                   && ec <= OSSL_QUIC_ERR_CRYPTO_ERR_END) {
            unsigned alert = (unsigned)(ec - OSSL_QUIC_ERR_CRYPTO_ERR_BEGIN);

            Ns_Log(Notice,
                   "QUIC close: remote=%d class=CRYPTO_ERROR "
                   "tls_alert=%u reason='%s'",
                   (cciPtr->flags & SSL_CONN_CLOSE_FLAG_LOCAL) == 0u,
                   alert,
                   cciPtr->reason != NULL ? cciPtr->reason : "");
        } else {
            const bool local = (cciPtr->flags & SSL_CONN_CLOSE_FLAG_LOCAL) != 0u;

            Ns_Log(local ? Warning : Notice,
                   "QUIC close: origin=%s class=transport code=0x%llx reason='%s'",
                   local ? "local" : "remote",
                   (unsigned long long)cciPtr->error_code,
                   cciPtr->reason != NULL ? cciPtr->reason : "");
        }
    } else {
        Ns_Log(Ns_LogQuicDebug, "[%lld] conn_close_info: not a transport failure", (long long)dc->iter);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * ossl_conn_maybe_log_first_shutdown --
 *
 *      Helper to detect and log the first QUIC connection shutdown.
 *      When the shutdown state changes from open to closed, logs
 *      transport or TLS close info and key stream states.
 *
 * Results:
 *      Returns NS_TRUE if this is the first shutdown; otherwise NS_FALSE.
 *
 *----------------------------------------------------------------------
 */
static bool
ossl_conn_maybe_log_first_shutdown(ConnCtx *cc, const char *label)
{
    NsTLSConfig *dc = cc->dc;
    bool         fired = NS_FALSE;
    int          sd = SSL_get_shutdown(cc->h3ssl.conn);

    if (sd != 0 && cc->last_sd == 0) {
        if (!cc->shutdownReported) {
            SSL_CONN_CLOSE_INFO cci;

            if (SSL_get_conn_close_info(cc->h3ssl.conn,
                                       &cci, sizeof(cci)) == 1) {
                if ((cci.flags & SSL_CONN_CLOSE_FLAG_TRANSPORT) != 0u) {
                    ossl_conn_log_close_info(dc, &cci);
                } else {
                    Ns_Log(Notice,
                           "[%lld] QUIC conn %p entering shutdown (%s): "
                           "state=%d close origin=%s class=application "
                           "code=0x%llx reason='%s'",
                           (long long)dc->iter,
                           (void *)cc->h3ssl.conn, label, sd,
                           (cci.flags & SSL_CONN_CLOSE_FLAG_LOCAL) != 0u
                           ? "local" : "remote",
                           (unsigned long long)cci.error_code,
                           cci.reason != NULL ? cci.reason : "");
                }
            } else {
                Ns_Log(Notice,
                       "[%lld] QUIC conn %p entering shutdown (%s): "
                       "state=%d close information unavailable",
                       (long long)dc->iter,
                       (void *)cc->h3ssl.conn, label, sd);
            }
        }

        if (Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
            ossl_stream_log_state(dc, cc->h3ssl.cstream, "server-ctrl");
            ossl_stream_log_state(dc, cc->h3ssl.pstream, "server-qpack-enc");
            ossl_stream_log_state(dc, cc->h3ssl.rstream, "server-qpack-dec");
        }
        fired = NS_TRUE;
    }
    cc->last_sd = sd;

    return fired;
}

/*
 *----------------------------------------------------------------------
 *
 * ossl_stream_log_state --
 *
 *      Helper to log the current state of a QUIC stream, including
 *      stream ID, type, read/write state, and internal I/O flags.
 *      The stream may be NULL if shutdown starts before it is opened.
 *
 * Results:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static void
ossl_stream_log_state(NsTLSConfig *dc, SSL *stream, const char *label)
{
    uint64_t   sid;
    StreamCtx *sc;

    if (stream == NULL) {
        Ns_Log(Ns_LogQuicDebug, "[%lld] %s: (no stream)", (long long)dc->iter, label);
        return;
    }
    sid = SSL_get_stream_id(stream);
    sc = SSL_get_ex_data(stream, dc->u.h3.sc_idx);

    if (!sc || !sc->ssl) {
        Ns_Log(Ns_LogQuicDebug, "[%lld] %s sid=%llu: (no ctx/ssl)", (long long)dc->iter, label, (long long)sid);
        return;
    }
    Ns_Log(Ns_LogQuicDebug, "[%lld] %s sid=%llu: type=%d rs=%d ws=%d io_state %.2x",
           (long long)dc->iter, label, (long long)sid, SSL_get_stream_type(stream),
           SSL_get_stream_read_state(stream), SSL_get_stream_write_state(stream),
           StreamCtxIoState(sc));
}

/*
 *----------------------------------------------------------------------
 *
 * ossl_log_stream_and_conn_states --
 *
 *      Helper to log QUIC stream and connection state details for
 *      debugging. Reports mismatched read/write states against the
 *      expected value and includes stream type, shutdown state, and
 *      I/O flags. Used to track stream lifecycles and diagnose
 *      protocol-level anomalies.
 *
 * Results:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static void
ossl_log_stream_and_conn_states(ConnCtx *cc, SSL *s, SSL *conn, int st_expect, const char *where)
{
    NsTLSConfig *dc = cc->dc;
    int64_t      sid = (int64_t)SSL_get_stream_id(s);
    int          st = SSL_get_stream_type(s);
    int          rs = SSL_get_stream_read_state(s);
    int          ws = SSL_get_stream_write_state(s);
    int          sd = conn ? SSL_get_shutdown(conn) : -1;
    StreamCtx   *sc = SSL_get_ex_data(s, dc->u.h3.sc_idx);
    bool         check_read = NS_FALSE, check_write = NS_FALSE;

    if (sc != NULL) {
        switch (sc->kind) {
        case H3_KIND_CTRL:
        case H3_KIND_QPACK_ENCODER:
        case H3_KIND_QPACK_DECODER:
            check_write = NS_TRUE;
            break;

        case H3_KIND_CLIENT_UNI:
            check_read = NS_TRUE;
            break;

        case H3_KIND_BIDI_REQ:
        case H3_KIND_UNKNOWN:
        default:
            check_read = NS_TRUE;
            check_write = NS_TRUE;
        }
    }

    if (sc == NULL) {
        Ns_Log(Ns_LogQuicDebug,
               "[%lld] H3[%lld] %s: NO SC, ssl=%p type=%d (%s) rs=%d (%s) ws=%d (%s) conn.sd=%d",
               (long long)dc->iter, (long long)sid, where, (void*)s,
               st, ossl_quic_stream_type_str(st),
               rs, ossl_quic_stream_state_str(rs),
               ws, ossl_quic_stream_state_str(ws),
               sd);
    } else if (check_read && check_write && ( ws != st_expect || rs != st_expect)) {
        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] %s: ssl=%p BIDI read %s write %s io_state %.2x",
               (long long)dc->iter, (long long)sid, where, (void*)s,
               ossl_quic_stream_state_str(rs),
               ossl_quic_stream_state_str(ws),
               StreamCtxIoState(sc));
    } else if (check_write && ws != st_expect) {
        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] %s: ssl=%p write %s io_state %.2x",
               (long long)dc->iter, (long long)sid, where, (void*)s,
               ossl_quic_stream_state_str(ws),
               StreamCtxIoState(sc));
    } else if (check_read && rs != st_expect) {
        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] %s: ssl=%p read %s io_state %.2x",
               (long long)dc->iter, (long long)sid, where, (void*)s,
               ossl_quic_stream_state_str(rs),
               StreamCtxIoState(sc));
    }
}

/*
 *----------------------------------------------------------------------
 *
 * ossl_log_handshake_state --
 *
 *      Logs the current TLS/QUIC handshake state of a connection,
 *      including its descriptive state name and numeric identifier.
 *      If ALPN negotiation succeeded, logs the negotiated protocol.
 *
 * Results:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static void ossl_log_handshake_state(SSL *conn) {
    unsigned int         state = SSL_get_state(conn);
    const char          *name = SSL_state_string_long(conn);
    const unsigned char *alpn;
    unsigned int         len;

    Ns_Log(Ns_LogQuicDebug, "Handshake state: %s (%u)", name, state);

    // Log ALPN status
    SSL_get0_alpn_selected(conn, &alpn, &len);
    if (len > 0) {
        Ns_Log(Ns_LogQuicDebug, "Handshake state: Negotiated ALPN: %s", alpn);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * ossl_log_error_detail --
 *
 *      Helper to log detailed OpenSSL and system error information.
 *      Retrieves the most recent OpenSSL error, formats it into a
 *      readable string, and logs it together with errno and context.
 *      Clears the OpenSSL error queue after logging.
 *
 * Results:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static void
ossl_log_error_detail(int err, const char *msg)
{
    unsigned long osslerr = ERR_peek_error();
    char buf[256];

    buf[0] = 0;
    if (osslerr != 0) {
        ERR_error_string_n(osslerr, buf, sizeof(buf));
        Ns_Log(Error, "%s: err=%d errno=%d (%s) ossl=%lu (%s)",
               msg, err, errno, strerror(errno), osslerr, buf);
        ERR_clear_error();
    }
}


/*
 *----------------------------------------------------------------------
 *
 * ossl_alert_desc_str, ossl_hs_type_str --
 *
 *      Utility functions that map numeric OpenSSL/TLS protocol codes
 *      to human-readable string descriptions for diagnostic logging.
 *
 *      ossl_alert_desc_str() returns a textual label for common TLS
 *      alert codes (e.g., "handshake_failure", "illegal_parameter").
 *
 *      ossl_hs_type_str() returns the descriptive name of a TLS/QUIC
 *      handshake message type (e.g., "ClientHello", "Certificate",
 *      "Finished"), aiding debugging and trace output.
 *
 *      ossl_quic_stream_state_str() maps QUIC stream state constants
 *      (e.g., SSL_STREAM_STATE_OK, SSL_STREAM_STATE_FINISHED) to
 *      readable identifiers.
 *
 *      ossl_quic_stream_type_str() converts QUIC stream direction
 *      or role types (e.g., bidi, read, write) into symbolic labels.
 *
 * Results:
 *      Each function returns a constant string describing the numeric
 *      code passed in. Intended for debug and trace logging only.
 *
 *----------------------------------------------------------------------
 */
static const char *ossl_alert_desc_str(unsigned char d) {
    switch(d){
    case 10: return "unexpected_message";
    case 20: return "bad_record_mac";
    case 40: return "handshake_failure";
    case 42: return "bad_certificate";
    case 47: return "illegal_parameter";
    case 70: return "protocol_version";
    case 80: return "internal_error";
    case 109: return "missing_extension";
    default: return "alert(?)";
    }
}

static const char *ossl_hs_type_str(unsigned t) {
    switch(t) {
    case 0x01: return "ClientHello";
    case 0x02: return "ServerHello";
    case 0x04: return "NewSessionTicket";   // post-handshake
    case 0x08: return "EncryptedExtensions";
    case 0x0b: return "Certificate";
    case 0x0c: return "ServerKeyExchange/TLS1.2";
    case 0x0d: return "CertificateRequest";
    case 0x0e: return "ServerHelloDone/TLS1.2";
    case 0x0f: return "CertificateVerify";
    case 0x14: return "Finished";
    case 0x18: return "KeyUpdate";           // forbidden in QUIC
    default:   return "Handshake(?)";
    }
}

static const char *ossl_quic_stream_state_str(int ss) {
    switch (ss) {
    case SSL_STREAM_STATE_NONE:         return "STREAM_STATE_NONE";
    case SSL_STREAM_STATE_OK:           return "STREAM_STATE_OK";
    case SSL_STREAM_STATE_WRONG_DIR:    return "STREAM_STATE_WRONG_DIR";
    case SSL_STREAM_STATE_FINISHED:     return "STREAM_STATE_FINISHED";
    case SSL_STREAM_STATE_RESET_LOCAL:  return "STREAM_STATE_RESET_LOCAL";
    case SSL_STREAM_STATE_RESET_REMOTE: return "STREAM_STATE_RESET_REMOTE";
    case SSL_STREAM_STATE_CONN_CLOSED:  return "STREAM_STATE_CONN_CLOSED";
    }
    return "STREAM_STATE_UNKNOWN";
}

static const char *ossl_quic_stream_type_str(int ss) {
    switch (ss) {
    case SSL_STREAM_TYPE_NONE:    return "STREAM_TYPE_NONE";
    case SSL_STREAM_TYPE_BIDI:    return "STREAM_TYPE_BIDI";
    case SSL_STREAM_TYPE_READ:    return "STREAM_TYPE_READ";
    case SSL_STREAM_TYPE_WRITE:   return "STREAM_TYPE_WRITE";
    }
    return "STREAM_TYPE_UNKNOWN";
}

/*
 *----------------------------------------------------------------------
 *
 * ossl_content_type_str --
 *
 *      Return a human-readable description for a TLS or QUIC
 *      record-layer content_type value. This includes both
 *      the standard TLS record types defined by SSL3_RT_*
 *      (such as Handshake, Alert, or ApplicationData) and
 *      OpenSSL's internal "pseudo" types used for debugging
 *      and tracing QUIC frames (e.g., QUICPacket, QUICFrameHeader).
 *
 * Results:
 *      Returns a pointer to a static string describing the
 *      provided content_type value, or a formatted "Unknown(n)"
 *      string for unrecognized types.
 *
 * Side effects:
 *      None (aside from using a static buffer for unknown values).
 *
 *----------------------------------------------------------------------
 */
static const char *ossl_content_type_str(int content_type)
{
    static char buf[32];

    switch (content_type) {
    case SSL3_RT_CHANGE_CIPHER_SPEC:
        return "ChangeCipherSpec";
    case SSL3_RT_ALERT:
        return "Alert";
    case SSL3_RT_HANDSHAKE:
        return "Handshake";
    case SSL3_RT_APPLICATION_DATA:
        return "ApplicationData";
    case SSL3_RT_HEADER:
        return "RecordHeader";
    case SSL3_RT_INNER_CONTENT_TYPE:
        return "InnerContentType";
    case SSL3_RT_QUIC_DATAGRAM:
        return "QUICDatagram";
    case SSL3_RT_QUIC_PACKET:
        return "QUICPacket";
    case SSL3_RT_QUIC_FRAME_FULL:
        return "QUICFrameFull";
    case SSL3_RT_QUIC_FRAME_HEADER:
        return "QUICFrameHeader";
    case SSL3_RT_QUIC_FRAME_PADDING:
        return "QUICFramePadding";
    default:
        snprintf(buf, sizeof(buf), "Unknown(%d)", content_type);
        return buf;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * ossl_msg_cb --
 *
 *      OpenSSL message callback for detailed TLS/QUIC protocol tracing.
 *      Invoked by OpenSSL whenever a record is sent or received when
 *      SSL_CTX_set_msg_callback() is enabled.
 *
 *      The function decodes and logs key message types:
 *        * TLS Handshake records - reports message direction, type,
 *          and length using ossl_hs_type_str().
 *        * Alerts - logs alert level and description using
 *          ossl_alert_desc_str().
 *        * QUIC/TLS 1.3 NewSessionTicket - parses and logs key fields
 *          (lifetime, age_add, nonce_len, ticket_len) to assist in
 *          diagnosing malformed tickets.
 *
 *      Special warnings are emitted for KeyUpdate and post-handshake
 *      CertificateRequest messages, which are invalid in QUIC.
 *      Any unrecognized record types are logged generically via
 *      ossl_content_type_str().
 *
 * Results:
 *      None. Information is emitted to the server log for debugging.
 *
 * Side effects:
 *      Diagnostic log output via Ns_Log(); no modification of OpenSSL state.
 *
 *----------------------------------------------------------------------
 */
static void ossl_msg_cb(int write_p, int UNUSED(version), int content_type,
                        const void *buf, size_t len, SSL *ssl, void *UNUSED(arg))
{
    const unsigned char *p = (const unsigned char *)buf;

    if (content_type == SSL3_RT_HANDSHAKE && len >= 1) {
        unsigned htype = p[0];
        const char *dir = write_p ? "Sent" : "Received";

        Ns_Log(Ns_LogQuicDebug, "TLS %s: Handshake type=%u (%s) len=%zu",
               dir, htype, ossl_hs_type_str(htype), len);

        // If it *is* NewSessionTicket, dump the first fields to catch malformed encoding
        if (htype == 0x04 && len >= 5) {
            const unsigned char *q = p + 4;              // skip Handshake header

            // TLS1.3 NST structure starts at p[0]=type(1), p[1..3]=len(3)
            if (len >= 17) {
                uint32_t lifetime, age_add, nonce_len;

                lifetime = (uint32_t)((q[0]<<24)|(q[1]<<16)|(q[2]<<8)|q[3]); q+=4;
                age_add  = (uint32_t)((q[0]<<24)|(q[1]<<16)|(q[2]<<8)|q[3]); q+=4;
                nonce_len = *q++;
                Ns_Log(Ns_LogQuicDebug, "  NST: lifetime=%u age_add=%u nonce_len=%u",
                       lifetime, age_add, nonce_len);
                if (4+4+1+nonce_len+2 <= len-4) {
                    unsigned ticket_len;

                    q += nonce_len;
                    ticket_len = (unsigned)(q[0]<<8)|q[1]; q+=2;
                    Ns_Log(Ns_LogQuicDebug, "  NST: ticket_len=%u ext_remaining=%zu",
                           ticket_len, (size_t)(len - (size_t)(q - p) - ticket_len));
                }
            }
        }
        if (htype == 0x18) { // KeyUpdate (forbidden in QUIC)
            Ns_Log(Warning, "  WARNING: TLS KeyUpdate seen (QUIC forbids this)");
        }
        if (htype == 0x0d && write_p) { // server-side post-HS cert request (forbidden)
            Ns_Log(Warning, "  WARNING: post-handshake CertificateRequest seen (forbidden in QUIC)");
        }

    } else if(content_type == SSL3_RT_ALERT && len >= 2 ){
        const char *dir = write_p ? "Sent" : "Received";
        unsigned char level = p[0], desc = p[1];
        Ns_Log(Ns_LogQuicDebug, "TLS %s: ALERT level=%u desc=%u (%s)",
               dir, level, desc, ossl_alert_desc_str(desc));

    } else {
        Ns_Log(Ns_LogQuicDebug, "TLS %p %s: %s (%zu bytes)", (void*)ssl,
               write_p ? "Sent" : "Received",
               ossl_content_type_str(content_type),
               len);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * ossl_cc_exdata_free, ossl_sc_exdata_free --
 *
 *      OpenSSL ex_data cleanup callbacks for QUIC connection and
 *      stream contexts. These functions are automatically invoked
 *      by OpenSSL when an SSL object (connection or stream) holding
 *      custom application data is freed.
 *
 *      ossl_cc_exdata_free() handles per-connection (ConnCtx)
 *      cleanup, while ossl_sc_exdata_free() handles per-stream
 *      (StreamCtx) cleanup. Both log the event and delegate actual
 *      resource release to ConnCtxFree() or StreamCtxFree().
 *
 * Results:
 *      None. The associated context memory is released if present.
 *
 * Side effects:
 *      May trigger logging and free related QUIC or HTTP/3 stream
 *      state.
 *
 *----------------------------------------------------------------------
 */

static void
ossl_cc_exdata_free(void *parent, void *ptr, CRYPTO_EX_DATA *UNUSED(ad),
                    int UNUSED(idx), long UNUSED(argl), void *UNUSED(argp))
{
    ConnCtx *cc = ptr;

    if (cc != NULL) {
        Ns_Log(Ns_LogQuicDebug,
               "ossl_cc_exdata_free calls ConnCtxFree %p parent %p",
               (void *)cc, parent);
        ConnCtxFree(cc);
    }
}

static void ossl_sc_exdata_free(void *parent, void *ptr, CRYPTO_EX_DATA *UNUSED(ad),
                                int UNUSED(idx), long UNUSED(argl), void *UNUSED(argp)) {
    StreamCtx *sc = ptr;
    if (sc != NULL) {
        Ns_Log(Ns_LogQuicDebug, "ossl_sc_exdata_free calls StreamCtxFree %p parent %p", (void*)ptr, (void*)parent);
        StreamCtxFree(ptr);
    }
}

static void ConnCtxPrintSidTable(ConnCtx *cc) {
    Tcl_HashSearch hs;
    Tcl_HashEntry *e = Tcl_FirstHashEntry(&cc->streams, &hs);

    Ns_Log(Ns_LogQuicDebug, "H3 SidTable for ConnCtx %p h3conn %p h3ssl %p",
           (void*)cc, (void*)cc->h3conn,  (void*)cc->h3ssl.conn);

    for (;  e != NULL; e = Tcl_NextHashEntry(&hs)) {
        int64_t    sid = PTR2LONG(Tcl_GetHashKey(&cc->streams, e));
        StreamCtx *sc = Tcl_GetHashValue(e);

        Ns_Log(Ns_LogQuicDebug, "H3 ... sid %lld sc %p h3_sid %lld quic_sid %lld ssl %p nsSock %d",
               (long long)sid, (void*)sc,
               (long long)sc->h3_sid, (long long)sc->quic_sid, (void*)sc->ssl,
               sc->nsSock == NULL ? -1 : sc->nsSock->sock
               );
    }
}


/*======================================================================
 * Function Implementations: QUIC Transport Layer
 *======================================================================
 */

/*
 *----------------------------------------------------------------------
 *
 * quic_conn_drive_handshake --
 *
 *      Advance the TLS handshake on a QUIC connection. On failure,
 *      collect peer and connection-close information and drain the
 *      OpenSSL error stack into a single log entry. Select the log
 *      severity according to the available failure information.
 *
 * Results:
 *      1  - Handshake completed.
 *      0  - Handshake requires further network I/O.
 *     -1  - Handshake failed or the connection is shutting down.
 *
 * Side effects:
 *      Advances the connection's handshake state, consumes the current
 *      thread's OpenSSL error queue, and may emit diagnostic messages.
 *
 *----------------------------------------------------------------------
 */
static int
quic_conn_drive_handshake(NsTLSConfig *dc, SSL *conn)
{
    int           ret, err, savedErrno;
    unsigned long osslerr;

    if (Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
        const char *servername =
            SSL_get_servername(conn, TLSEXT_NAMETYPE_host_name);

        Ns_Log(Ns_LogQuicDebug,
               "quic_conn_drive_handshake servername <%s>",
               servername != NULL ? servername : "");
    }

    ERR_clear_error();

    ret = SSL_do_handshake(conn);
    savedErrno = ns_sockerrno;

    if (ret == 1) {
        if (Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
            ConnCtx    *cc = SSL_get_ex_data(conn, dc->u.h3.cc_idx);
            int         ed = SSL_get_early_data_status(conn);
            const char *eds =
                (ed == SSL_EARLY_DATA_ACCEPTED) ? "accepted" :
                (ed == SSL_EARLY_DATA_REJECTED) ? "rejected" :
                (ed == SSL_EARLY_DATA_NOT_SENT) ? "not-sent" : "unknown";

            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] Handshake completed for %p "
                   "(early-data status: %s)",
                   (long long)dc->iter, (void *)conn, eds);
            if (cc != NULL) {
                cc->shutdownReported = NS_TRUE;
            }
        }
        return 1;
    }

    err = SSL_get_error(conn, ret);
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
        return 0;
    }

    osslerr = ERR_peek_error();

    {
        struct NS_SOCKADDR_STORAGE sa;
        socklen_t                  saLen = (socklen_t)sizeof(sa);
        SSL_CONN_CLOSE_INFO        cci;
        Tcl_DString                errorContext;
        char                       ipString[NS_IPADDR_SIZE];
        const char                *peer = "unknown";
        Ns_LogSeverity             severity = Warning;
        bool                       protocolShutdown;
        int                        marked;

        protocolShutdown =
            err == SSL_ERROR_SSL
            && osslerr != 0u
            && ERR_GET_LIB(osslerr) == ERR_LIB_SSL
            && ERR_GET_REASON(osslerr) == SSL_R_PROTOCOL_IS_SHUTDOWN;

        /*
         * Preserve the handshake error queue while obtaining diagnostic
         * metadata. Discard any errors added by these lookups.
         */
        marked = ERR_set_mark();

        if (quic_conn_set_sockaddr(conn, (struct sockaddr *)&sa, &saLen)) {
            const char *address =
                ns_inet_ntop((struct sockaddr *)&sa,
                             ipString, sizeof(ipString));

            if (address != NULL) {
                peer = address;
            }
        }

        Tcl_DStringInit(&errorContext);
        Ns_DStringPrintf(&errorContext,
                         "QUIC transport peer %s conn %p: "
                         "handshake failed; SSL_get_error=%d",
                         peer, (void *)conn, err);

        if (err == SSL_ERROR_SYSCALL && savedErrno != 0) {
            Ns_DStringPrintf(&errorContext, "; socket error %d (%s)",
                             savedErrno, ns_sockstrerror(savedErrno));
        }

        if (SSL_get_conn_close_info(conn, &cci, sizeof(cci)) == 1) {
            const char *origin =
                (cci.flags & SSL_CONN_CLOSE_FLAG_LOCAL) != 0u
                ? "local" : "remote";

            if ((cci.flags & SSL_CONN_CLOSE_FLAG_TRANSPORT) != 0u) {
                uint64_t ec = cci.error_code;

                if (ec >= OSSL_QUIC_ERR_CRYPTO_ERR_BEGIN
                    && ec <= OSSL_QUIC_ERR_CRYPTO_ERR_END) {
                    severity = Notice;
                    Ns_DStringPrintf(&errorContext,
                                     "; close origin=%s class=CRYPTO_ERROR "
                                     "tls_alert=%u",
                                     origin,
                                     (unsigned)(ec
                                                - OSSL_QUIC_ERR_CRYPTO_ERR_BEGIN));
                } else {
                    if (protocolShutdown
                        && (ec == OSSL_QUIC_ERR_NO_ERROR
                            || ec == OSSL_QUIC_LOCAL_ERR_IDLE_TIMEOUT)) {
                        severity = Ns_LogQuicDebug;
                    }

                    Ns_DStringPrintf(&errorContext,
                                     "; close origin=%s class=transport "
                                     "code=0x%llx",
                                     origin, (unsigned long long)ec);
                }
            } else {
                severity = cci.error_code == 0u && protocolShutdown
                    ? Ns_LogQuicDebug : Notice;

                Ns_DStringPrintf(&errorContext,
                                 "; close origin=%s class=application "
                                 "code=0x%llx",
                                 origin,
                                 (unsigned long long)cci.error_code);
            }

            if (cci.reason != NULL && *cci.reason != '\0') {
                Ns_DStringPrintf(&errorContext, "; reason='%s'", cci.reason);
            }
        }

        /*
         * Known internal failures remain errors even when accompanied
         * by a TLS connection-close alert.
         */
        if (osslerr != 0u
            && (ERR_GET_REASON(osslerr) == ERR_R_INTERNAL_ERROR
                || ERR_GET_REASON(osslerr) == ERR_R_MALLOC_FAILURE)) {
            severity = Error;
        }

        if (marked != 0) {
            (void)ERR_pop_to_mark();
        } else {
            ERR_clear_error();
        }

        /*
         * Remove the first error exactly once, then let the shared
         * helper report it together with the remaining stack.
         */
        osslerr = ERR_get_error();
        if (osslerr != 0u) {
            NsTLSDrainErrorStack(severity, errorContext.string, osslerr);
        } else {
            Ns_Log(severity, "%s", errorContext.string);
        }

        Tcl_DStringFree(&errorContext);
    }

    return -1;
}

/*
 *----------------------------------------------------------------------
 *
 * quic_conn_finish_handshake --
 *
 *      Complete the one-time HTTP/3 connection setup after OpenSSL has
 *      finished the QUIC/TLS handshake.
 *
 *      If the handshake is complete and has not already been processed,
 *      the function records its completion, creates and binds the required
 *      server control and QPACK streams, and updates the connection's
 *      poll interest. The incoming-stream policy is configured earlier,
 *      when the connection is accepted.
 *
 * Arguments:
 *      cc - Connection context whose QUIC/TLS handshake state is checked.
 *
 * Results:
 *       1 - The completed handshake was processed successfully.
 *       0 - The handshake is not complete or was processed previously.
 *      -1 - Post-handshake HTTP/3 setup failed.
 *
 * Side effects:
 *      May set cc->handshake_done, create and register the server-initiated
 *      unidirectional streams, bind them to nghttp3, record driver progress,
 *      update the connection's poll interest, and write diagnostic messages
 *      to the server log.
 *
 *----------------------------------------------------------------------
 */
static int
quic_conn_finish_handshake(ConnCtx *cc)
{
    NsTLSConfig *dc   = cc->dc;
    SSL         *conn = cc->h3ssl.conn;

    if (cc->handshake_done) {
        return 0;
    }

    if (!SSL_is_init_finished(conn)) {
        return 0;
    }

    cc->handshake_done = NS_TRUE;
    QuicNoteProgress(dc);

    /*
     * The incoming-stream policy is already installed when the connection
     * is accepted. Create and bind the required local HTTP/3 streams now.
     */
    {
        char *errorMsg = NULL;

        if (quic_conn_open_server_uni_streams(cc, &cc->h3ssl, &errorMsg) != 0) {
            Ns_Log(Error,
                   "[%lld] H3 conn %p: server uni-stream setup failed: %s",
                   (long long)dc->iter,
                   (void *)conn,
                   errorMsg != NULL ? errorMsg : "unspecified failure");
            ns_free(errorMsg);
            return -1;
        }
    }

# if defined(HAVE_OPENSSL_4_1)
    if (Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
        uint64_t peer_max_udp_payload = 0u;

        if (SSL_get_feature_peer_request_uint(conn, SSL_VALUE_QUIC_UDP_PAYLOAD_SIZE_MAX,&peer_max_udp_payload) == 0) {
            Ns_Log(Warning,
                   "[%lld] H3 conn: failed to obtain max UDP payload",
                   (long long)dc->iter);
        } else {
            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] H3 conn: peer maximum UDP receive payload: %llu",
                   (long long)dc->iter, peer_max_udp_payload);
        }
    }
# endif

    ossl_conn_maybe_log_first_shutdown(cc, "after quic_conn_open_server_uni_streams");

    PollsetUpdateConnPollInterest(cc);
    return 1;
}


#ifdef QUIC_MEM_STATS
/*
 *----------------------------------------------------------------------
 *
 * QuicMemStatsStreamFreeCall --
 *
 *      Record an impending SSL_free() call for a QUIC stream according to
 *      the stream's HTTP/3 kind.
 *
 *      This helper updates the per-kind diagnostic counters used to verify
 *      that stream SSL objects are reclaimed consistently. It does not
 *      unregister the stream context or free the SSL object itself.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Increments the SSL stream-free counter corresponding to the stream's
 *      H3StreamKind.
 *
 *----------------------------------------------------------------------
 */
static void
QuicMemStatsStreamFreeCall(const StreamCtx *sc)
{
    NS_NONNULL_ASSERT(sc != NULL);

    switch (sc->kind) {
    case H3_KIND_BIDI_REQ:
        QuicMemStatsIncr(
            &quicMemStats.counters.ssl_stream_free_call_bidi_req);
        break;

    case H3_KIND_CTRL:
        QuicMemStatsIncr(
            &quicMemStats.counters.ssl_stream_free_call_control);
        break;

    case H3_KIND_QPACK_ENCODER:
        QuicMemStatsIncr(
            &quicMemStats.counters.ssl_stream_free_call_qpack_encoder);
        break;

    case H3_KIND_QPACK_DECODER:
        QuicMemStatsIncr(
            &quicMemStats.counters.ssl_stream_free_call_qpack_decoder);
        break;

    case H3_KIND_CLIENT_UNI:
        QuicMemStatsIncr(
            &quicMemStats.counters.ssl_stream_free_call_client_uni);
        break;

    case H3_KIND_UNKNOWN:
        QuicMemStatsIncr(
            &quicMemStats.counters.ssl_stream_free_call_unknown);
        break;
    }
}
#endif /* QUIC_MEM_STATS */
/*
 *----------------------------------------------------------------------
 *
 * quic_conn_enter_shutdown --
 *
 *      Close a QUIC connection and detach its streams. The pollset
 *      reclaims the connection and stream resources after this returns.
 *
 *      The function:
 *        * Marks the connection as closing (app-level state flag)
 *        * Disables further writes
 *        * Logs the shutdown reason
 *        * Attempts QUIC CONNECTION_CLOSE and processes pending
 *          transport events. A nonzero errorCode requests an immediate
 *          application close without waiting for stream output to drain.
 *        * Iterates through the pollset to detach all
 *          associated streams, disabling read/write interest and
 *          unregistering their StreamCtx mappings
 *        * Finally marks the connection's own pollset entry as dead
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Schedules the connection and its streams for deferred cleanup.
 *      Emits diagnostic logs through Ns_Log().
 *
 *----------------------------------------------------------------------
 */
static void
quic_conn_enter_shutdown(ConnCtx *cc, const char *why, uint64_t errorCode)
{
    NsTLSConfig *dc = cc->dc;
    SSL         *conn;

    conn = cc->h3ssl.conn;
    if (conn == NULL) {
        return; /* already freed */
    }

    h3_conn_mark_closing(cc);

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3D QUIC conn %p enter shutdown: %s",
           (long long)dc->iter, (void*)conn, (why ? why : "unspecified"));

    /* Try to emit CONNECTION_CLOSE; harmless if already closing. */
    if (errorCode != 0u) {
        const SSL_SHUTDOWN_EX_ARGS args = {
            .quic_error_code = errorCode,
            .quic_reason = why
        };
        const uint64_t flags = SSL_SHUTDOWN_FLAG_NO_BLOCK
            | SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_STREAM_FLUSH;

        (void)SSL_shutdown_ex(conn, flags, &args, sizeof(args));
    } else {
        (void)SSL_shutdown(conn);
    }
    /*
     * Once only. This previously called SSL_handle_events() a second time as an
     * argument to Ns_Log() - a side effect inside a log statement, evaluated even
     * when the severity is disabled.
     */
    (void)SSL_handle_events(conn);
    Ns_Log(Ns_LogQuicDebug,
           "[%lld] SSL_handle_events in quic_conn_enter_shutdown conn %p",
           (long long)dc->iter, (void*)conn);

    /*
     * Remove all stream items owned by this connection and finally mark the
     * connection item itself for deferred cleanup by PollsetSweep().
     *
     * Stream ownership is resolved through the StreamCtx back-pointer,
     * not solely through cc_idx, since registered streams normally do
     * not carry cc_idx.
     */
    PollsetReapConnection(dc, cc, "conn shutdown");

    Ns_Log(Ns_LogQuicDebug,
           "H3 quic_conn_enter_shutdown '%s' marked conn %p dead",
           why, (void *)conn);
}

/*
 *----------------------------------------------------------------------
 *
 * quic_conn_has_live_requests --
 *
 *      Check whether a QUIC connection currently has any active
 *      streams that should keep it alive. The function iterates
 *      over all StreamCtx entries registered in the connection's
 *      stream hash table and returns NS_TRUE if at least one stream
 *      qualifies as "live" according to quic_stream_keeps_conn_alive().
 *
 * Results:
 *      Returns NS_TRUE if any active stream keeps the connection alive,
 *      NS_FALSE otherwise.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static bool
quic_conn_has_live_requests(ConnCtx *cc)
{
    Tcl_HashSearch it;
    Tcl_HashEntry *e = Tcl_FirstHashEntry(&cc->streams, &it);

    while (e) {
        StreamCtx *sc = (StreamCtx *)Tcl_GetHashValue(e);

        if (quic_stream_keeps_conn_alive(sc)) {
            return NS_TRUE;
        }
        e = Tcl_NextHashEntry(&it);
    }
    return NS_FALSE;
}

/*
 *----------------------------------------------------------------------
 *
 * quic_conn_can_be_freed --
 *
 *      Determine whether a QUIC connection can be safely released.
 *      This helper inspects the shutdown state, pending I/O events,
 *      and active request streams to ensure that the connection is
 *      fully quiescent before freeing its resources.
 *
 *      Specifically, the connection is eligible for cleanup when:
 *        * Both sides have completed the TLS/QUIC shutdown handshake,
 *        * There are no actionable poll events remaining, and
 *        * No live request streams are still keeping the connection alive.
 *
 * Results:
 *      Returns NS_TRUE if the connection can be safely freed,
 *      NS_FALSE otherwise.
 *
 * Side effects:
 *      Logs a notice when the connection becomes freeable.
 *
 *----------------------------------------------------------------------
 */
static inline bool
quic_conn_can_be_freed(SSL *conn, uint64_t revents, ConnCtx *cc)
{
    const int  sd            = SSL_get_shutdown(conn);
    const bool both_shutdown = (sd & SSL_SENT_SHUTDOWN) && (sd & SSL_RECEIVED_SHUTDOWN);
    const bool no_open_req   = !quic_conn_has_live_requests(cc);
    const bool no_actionable =
        (revents & (SSL_POLL_EVENT_IC|SSL_POLL_EVENT_OSB|SSL_POLL_EVENT_OSU|
                    SSL_POLL_EVENT_ISB|SSL_POLL_EVENT_ISU|
                    SSL_POLL_EVENT_R|SSL_POLL_EVENT_W)) == 0;

    if (both_shutdown && no_actionable && no_open_req) {
        Ns_Log(Ns_LogQuicDebug, "H3 quic_conn_can_be_freed %p", (void *)conn);
    }
    return both_shutdown && no_actionable && no_open_req;
}


/*
 *----------------------------------------------------------------------
 *
 * quic_conn_set_sockaddr --
 *
 *      Extract the remote peer address from an OpenSSL QUIC connection
 *      and populate a standard sockaddr structure with it.
 *
 *      This helper uses SSL_get_peer_addr() (available in OpenSSL 3.3+)
 *      to retrieve the BIO_ADDR of the peer, converts it into a
 *      sockaddr_in or sockaddr_in6, and fills in the family, address,
 *      and port fields accordingly. On BSD-derived systems, it also
 *      sets the sin_len/sin6_len field.
 *
 * Results:
 *      Returns NS_TRUE on success (valid address written to *saPtr and *saLen),
 *      or NS_FALSE if no valid address could be extracted.
 *
 * Side effects:
 *      Allocates and frees a temporary BIO_ADDR object.
 *      Clears *saPtr before writing into it.
 *
 *----------------------------------------------------------------------
 */
static bool
quic_conn_set_sockaddr(SSL *ssl, struct sockaddr *saPtr, socklen_t *saLen)
{
    BIO_ADDR      *peer = NULL;
    int            result = NS_FALSE;

    peer = BIO_ADDR_new();
    if (peer != NULL && SSL_get_peer_addr(ssl, peer) != 0) {
        unsigned char  addr[16];
        size_t         alen   = 0;
        int            fam    = BIO_ADDR_family(peer);
        unsigned short port_n = port_n = BIO_ADDR_rawport(peer);

        memset(saPtr, 0, sizeof(struct sockaddr_storage));
        if (fam == AF_INET && BIO_ADDR_rawaddress(peer, addr, &alen) && alen == 4) {
            saPtr->sa_family = AF_INET;

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
            {
                uint8_t len8 = (uint8_t)sizeof(struct sockaddr_in);
                memcpy((char *)saPtr + offsetof(struct sockaddr_in, sin_len), &len8, sizeof len8);
            }
#endif
            {
                const size_t off = offsetof(struct sockaddr_in, sin_addr);
                memcpy((char *)saPtr + off, addr, 4);
            }
            {
                const size_t off = offsetof(struct sockaddr_in, sin_port);
                memcpy((char *)saPtr + off, &port_n, sizeof port_n);
            }
            *saLen = (socklen_t)sizeof(struct sockaddr_in);
            result = NS_TRUE;

        } else if (fam == AF_INET6 && BIO_ADDR_rawaddress(peer, addr, &alen) && alen == 16) {
            saPtr->sa_family = AF_INET6;

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
            {
                uint8_t len8 = (uint8_t)sizeof(struct sockaddr_in6);
                memcpy((char *)saPtr + offsetof(struct sockaddr_in6, sin6_len), &len8, sizeof len8);
            }
#endif
            {
                const size_t off = offsetof(struct sockaddr_in6, sin6_addr);
                memcpy((char *)saPtr + off, addr, 16);
            }
            {
                const size_t off = offsetof(struct sockaddr_in6, sin6_port);
                memcpy((char *)saPtr + off, &port_n, sizeof port_n);
            }
            *saLen = (socklen_t)sizeof(struct sockaddr_in6);
            result = NS_TRUE;
        }
    }
    if (peer != NULL) {
        BIO_ADDR_free(peer);
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * quic_conn_open_server_uni_streams --
 *
 *      Create and register the server's HTTP/3 control, QPACK encoder,
 *      and QPACK decoder streams, then bind them to nghttp3.
 *      SSL_STREAM_FLAG_ADVANCE permits stream creation before the peer
 *      grants sufficient unidirectional-stream credit.
 *
 *      Called once during HTTP/3 setup, with the server stream pointers
 *      initially NULL. On failure, capture the failing operation and
 *      available OpenSSL or nghttp3 error details before cleanup.
 *      The caller is responsible for logging the returned explanation.
 *
 * Results:
 *      Returns 0 on success and leaves *errorPtr NULL.
 *      Returns -1 on failure and sets *errorPtr to an allocated error
 *      description, which the caller must release with ns_free().
 *
 * Side effects:
 *      Allocates stream objects, registers their contexts and poll
 *      interest, and updates the stream pointers and IDs in *h3ssl.
 *      Binds the streams to nghttp3 and initiates HTTP/3 output and
 *      QUIC event processing.
 *
 *      On failure, detaches registered streams for deferred cleanup,
 *      frees unregistered stream objects, and clears cached pointers
 *      and IDs.
 *      Capturing an OpenSSL failure drains the calling thread's error
 *      queue. Diagnostic storage is allocated only on failure.
 *
 *      Does not log setup failures directly; existing debug and
 *      connection-shutdown diagnostics remain enabled.
 *
 *----------------------------------------------------------------------
 */
static int
quic_conn_open_server_uni_streams(ConnCtx *cc, struct h3ssl *h3ssl,
                                  char **errorPtr)
{
    NsTLSConfig   *dc = cc->dc;
    nghttp3_conn  *h3conn = cc->h3conn;
    SSL           *conn = h3ssl->conn;
    StreamCtx     *csc = NULL, *psc = NULL, *rsc = NULL;
    const uint64_t stream_flags =
        SSL_STREAM_FLAG_UNI | SSL_STREAM_FLAG_ADVANCE;
    const char    *failedOperation = NULL;
    int            bindResult = 0;

    NS_NONNULL_ASSERT(errorPtr != NULL);
    *errorPtr = NULL;

    if (conn == NULL) {
        *errorPtr = ns_strdup("no QUIC connection");
        return -1;
    }

    /*
     * Check each creation immediately, preserving its error stack
     * before another OpenSSL operation can change it.
     */
    ERR_clear_error();
    h3ssl->cstream = SSL_new_stream(conn, stream_flags);
    if (h3ssl->cstream == NULL) {
        failedOperation = "creating server control stream";
        goto openssl_err;
    }

    ERR_clear_error();
    h3ssl->pstream = SSL_new_stream(conn, stream_flags);
    if (h3ssl->pstream == NULL) {
        failedOperation = "creating server QPACK encoder stream";
        goto openssl_err;
    }

    ERR_clear_error();
    h3ssl->rstream = SSL_new_stream(conn, stream_flags);
    if (h3ssl->rstream == NULL) {
        failedOperation = "creating server QPACK decoder stream";
        goto openssl_err;
    }

    {
        int t0 = SSL_get_stream_type(h3ssl->cstream);
        int t1 = SSL_get_stream_type(h3ssl->pstream);
        int t2 = SSL_get_stream_type(h3ssl->rstream);

        Ns_Log(Ns_LogQuicDebug,
               "[%lld] H3 server unis: c=%d, p=%d, r=%d (expect WRITE=%d)",
               (long long)dc->iter, t0, t1, t2,
               SSL_STREAM_TYPE_WRITE);

        assert(t0 == SSL_STREAM_TYPE_WRITE);
        assert(t1 == SSL_STREAM_TYPE_WRITE);
        assert(t2 == SSL_STREAM_TYPE_WRITE);
    }

    ossl_conn_maybe_log_first_shutdown(
        cc, "quic_conn_open_server_uni_streams streams created");

    ERR_clear_error();

    csc = PollsetAddStreamRegister(cc, h3ssl->cstream, H3_KIND_CTRL);
    if (csc == NULL) {
        *errorPtr = ns_strdup("registering server control stream failed");
        goto cleanup_err;
    }
    h3ssl->cstream_id = csc->quic_sid;

    psc = PollsetAddStreamRegister(cc, h3ssl->pstream,
                                  H3_KIND_QPACK_ENCODER);
    if (psc == NULL) {
        *errorPtr = ns_strdup("registering server QPACK encoder stream failed");
        goto cleanup_err;
    }
    h3ssl->pstream_id = psc->quic_sid;

    rsc = PollsetAddStreamRegister(cc, h3ssl->rstream,
                                  H3_KIND_QPACK_DECODER);
    if (rsc == NULL) {
        *errorPtr = ns_strdup("registering server QPACK decoder stream failed");
        goto cleanup_err;
    }
    h3ssl->rstream_id = rsc->quic_sid;

    /*
     * Bind the control stream, followed by the local QPACK streams.
     */
    bindResult = nghttp3_conn_bind_control_stream(
        h3conn, (int64_t)h3ssl->cstream_id);
    if (bindResult != 0) {
        failedOperation = "binding server control stream";
        goto nghttp3_err;
    }

    ossl_conn_maybe_log_first_shutdown(
        cc, "quic_conn_open_server_uni_streams cstream bound");

    bindResult = nghttp3_conn_bind_qpack_streams(
        h3conn,
        (int64_t)h3ssl->pstream_id,
        (int64_t)h3ssl->rstream_id);
    if (bindResult != 0) {
        failedOperation = "binding server QPACK streams";
        goto nghttp3_err;
    }

    ossl_conn_maybe_log_first_shutdown(
        cc, "quic_conn_open_server_uni_streams qpack bound");

    (void)h3_conn_write_step(cc);
    {
        int rv = SSL_handle_events(conn);

        Ns_Log(Ns_LogQuicDebug,
               "[%lld] SSL_handle_events in "
               "quic_conn_open_server_uni_streams conn %p => %d",
               (long long)dc->iter, (void *)conn, rv);
    }

    Ns_Log(Ns_LogQuicDebug,
           "[%lld] H3 quic_conn_open_server_uni_streams:"
           " cstream %" PRIu64 " %p"
           " pstream %" PRIu64 " %p"
           " rstream %" PRIu64 " %p",
           (long long)dc->iter,
           h3ssl->cstream_id, (void *)h3ssl->cstream,
           h3ssl->pstream_id, (void *)h3ssl->pstream,
           h3ssl->rstream_id, (void *)h3ssl->rstream);
    return 0;

nghttp3_err:
    {
        Tcl_DString ds;
        char        codeBuffer[32];

        Tcl_DStringInit(&ds);
        Tcl_DStringAppend(&ds, failedOperation, TCL_INDEX_NONE);
        Tcl_DStringAppend(&ds, " failed: ", 9);
        Tcl_DStringAppend(&ds, nghttp3_strerror(bindResult), TCL_INDEX_NONE);

        snprintf(codeBuffer, sizeof(codeBuffer), " (%d)", bindResult);
        Tcl_DStringAppend(&ds, codeBuffer, TCL_INDEX_NONE);

        *errorPtr = Ns_DStringExport(&ds);
    }
    goto cleanup_err;

openssl_err:
    {
        Tcl_DString   ds;
        unsigned long errorCode = ERR_get_error();

        Tcl_DStringInit(&ds);
        Tcl_DStringAppend(&ds, failedOperation, TCL_INDEX_NONE);
        Tcl_DStringAppend(&ds, " failed", 7);

        if (errorCode != 0u) {
            Ns_DStringAppendTLSErrorStack(&ds, errorCode);
        } else {
            Tcl_DStringAppend(&ds, ": OpenSSL error stack empty",
                              TCL_INDEX_NONE);
        }

        *errorPtr = Ns_DStringExport(&ds);
    }

cleanup_err:
    /*
     * Once registered, the pollset owns the SSL object and will free
     * it after detachment. Free only the objects we still own here.
     */
    if (rsc != NULL) {
        PollsetDetachStream(rsc, "server QPACK decoder setup failed");
    } else {
        SSL_free(h3ssl->rstream);
    }
    if (psc != NULL) {
        PollsetDetachStream(psc, "server QPACK encoder setup failed");
    } else {
        SSL_free(h3ssl->pstream);
    }
    if (csc != NULL) {
        PollsetDetachStream(csc, "server control stream setup failed");
    } else {
        SSL_free(h3ssl->cstream);
    }

    h3ssl->rstream = h3ssl->pstream = h3ssl->cstream = NULL;
    h3ssl->rstream_id = h3ssl->pstream_id =
        h3ssl->cstream_id = (uint64_t)-1;

    return -1;
}

/*
 *----------------------------------------------------------------------
 *
 * quic_stream_accepted_null --
 *
 *      Handle cases where an attempt to accept a new QUIC stream returns
 *      NULL, i.e., no new stream is currently available or an error
 *      occurred during acceptance. This helper decodes the OpenSSL
 *      error condition and logs diagnostic information at appropriate
 *      severity levels.
 *
 *      The function distinguishes between benign "retry later" situations
 *      (SSL_ERROR_WANT_READ/WRITE/NONE), transient system conditions
 *      (EAGAIN, EINTR), and real protocol or transport failures
 *      (SSL_ERROR_SSL, SSL_ERROR_ZERO_RETURN, SSL_ERROR_SYSCALL, etc.).
 *
 * Arguments:
 *      cc - Connection context whose QUIC session (cc->h3ssl.conn)
 *           triggered a null stream accept.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Logs detailed messages describing the cause of the null accept,
 *      including OpenSSL and system-level error information.
 *      Marks the connection as closed (cc->conn_closed = NS_TRUE)
 *      when SSL_ERROR_ZERO_RETURN indicates remote shutdown.
 *
 *----------------------------------------------------------------------
 */
static void quic_stream_accepted_null(ConnCtx *cc)
{
    NsTLSConfig  *dc = cc->dc;
    unsigned long e;
    int           saved_errno = errno; /* capture before OpenSSL calls */
    int           aerr = SSL_get_error(cc->h3ssl.conn, 0);

    switch (aerr) {
    case SSL_ERROR_WANT_READ:
    case SSL_ERROR_WANT_WRITE:
    case SSL_ERROR_NONE:
        /* No stream ready, nothing fatal */
        break;

    case SSL_ERROR_SSL:
        e = ERR_peek_error();
        Ns_Log(Warning, "[%lld] H3 accept: SSL protocol error: %s",
               (long long)dc->iter, ERR_reason_error_string(e));
        break;

    case SSL_ERROR_ZERO_RETURN:
        Ns_Log(Ns_LogQuicDebug, "[%lld] H3 accept: QUIC connection closed (no more streams)",
               (long long)dc->iter);
        cc->conn_closed = NS_TRUE;
        break;

    case SSL_ERROR_WANT_CONNECT:
    case SSL_ERROR_WANT_ACCEPT:
        Ns_Log(Warning, "[%lld] H3 accept: unexpected WANT_CONNECT/ACCEPT "
               "(should not happen in QUIC!)", (long long)dc->iter);
        break;

    case SSL_ERROR_SYSCALL:
        e = ERR_peek_error();
        if (e != 0) {
            Ns_Log(Warning, "[%lld] H3 accept: SYSCALL with SSL error: %s",
                   (long long)dc->iter, ERR_reason_error_string(e));

        } else if (ERRNO_WOULDBLOCK(saved_errno) || saved_errno == EINTR) {
            Ns_Log(Debug, "[%lld] H3 accept: SYSCALL transient errno=%d (%s)",
                   (long long)dc->iter, saved_errno, strerror(saved_errno));

        } else if (saved_errno == 0) {
            /* Ambiguous in UDP/QUIC: treat as 'no stream now', not a hard close */
            Ns_Log(Debug, "[%lld] H3 accept: SYSCALL with errno=0 (ambiguous) -> retry later",
                   (long long)dc->iter);

        } else {
            Ns_Log(Warning, "[%lld] H3 accept: SYSCALL errno=%d (%s)",
                   (long long)dc->iter, saved_errno, strerror(saved_errno));
        }
        break;

    default:
        e = ERR_peek_error();
        Ns_Log(Warning, "[%lld] H3 accept: unexpected SSL error=%d (%s)",
               (long long)dc->iter, aerr,
               e ? ERR_reason_error_string(e) : "no details");
        ossl_log_error_detail(aerr, "set_incoming_stream_policy(conn)");

        break;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * quic_stream_keeps_conn_alive --
 *
 *      Determine whether a given HTTP/3 stream should keep its parent
 *      QUIC connection alive. This is used to delay connection teardown
 *      until all active client-initiated bidirectional streams have
 *      fully completed and no pending data remains.
 *
 *      The function considers only H3_KIND_BIDI_REQ streams (client
 *      request streams). Unidirectional or control streams never
 *      influence connection liveness.
 *
 *      A stream is considered "alive" if either its read or write
 *      side remains open (SSL_STREAM_STATE_OK) or if it has pending
 *      queued data that has not yet been transmitted or acknowledged.
 *      Once both halves have cleanly finished (H3_IO_RX_FIN and
 *      H3_IO_TX_FIN set) and all buffers are drained, the stream no
 *      longer keeps the connection alive.
 *
 * Arguments:
 *      sc - Stream context to test.
 *
 * Results:
 *      Returns NS_TRUE if the stream should prevent connection teardown,
 *      NS_FALSE otherwise.
 *
 * Side effects:
 *      None (reads only stream state and queues).
 *
 *----------------------------------------------------------------------
 */
static inline bool
quic_stream_keeps_conn_alive(StreamCtx *sc)
{
    if (sc->ssl == NULL) {
        return NS_FALSE;

    } else if (sc->kind != H3_KIND_BIDI_REQ) {
        /* Only client-initiated bidi requests gate connection teardown. */
        return NS_FALSE;

    } else {
        int rs = SSL_get_stream_read_state(sc->ssl);
        int ws = SSL_get_stream_write_state(sc->ssl);
        const uint32_t io_state = H3_IO_STATE(sc);
        const bool rx_open = (io_state & H3_IO_RX_FIN) == 0u && rs == SSL_STREAM_STATE_OK;
        const bool tx_open = (io_state & H3_IO_TX_FIN) == 0u && ws == SSL_STREAM_STATE_OK;

        NS_TA_ASSERT_HELD(sc->cc, affinity);

        /*
         * If either side remains open, the stream keeps the connection
         * alive.
         */
        if (rx_open || tx_open) {
            return NS_TRUE;
        }

        /*
         * A reset stream cannot deliver buffered data. StreamCtxFree()
         * will discard anything remaining.
         */
        if ((io_state & H3_IO_RESET) != 0u) {
            return NS_FALSE;
        }

        /*
         * Unread receive data keeps a normally closed stream alive.
         * Avoid inspecting transmit state until RX has drained.
         */
        if (sc->rx_len != sc->rx_off) {
            return NS_TRUE;
        }

        {
            const SharedTxStatus status =  SharedTxStatusRead(&sc->sh);
            const bool both_closed = (io_state & (H3_IO_RX_FIN | H3_IO_TX_FIN)) == (H3_IO_RX_FIN | H3_IO_TX_FIN);
            const bool closure_observed = both_closed || status.closed_by_app;

            /*
             * A normally closed stream keeps the connection alive until
             * all staged transmit data has drained and closure has been
             * observed.
             */
            return !(SharedTxStatusIsEmpty(&status) && closure_observed);
        }
    }
}

/*
 *----------------------------------------------------------------------
 *
 * quic_conn_stream_map_empty --
 *
 *      Determine whether a QUIC connection has any active request streams
 *      remaining.  Iterates over all StreamCtx entries in the connection's
 *      stream hash table and checks if any still "keep the connection alive"
 *      (i.e., are not fully closed or cleaned up).
 *
 * Results:
 *      Returns NS_TRUE if no live request streams remain (or if cc is NULL),
 *      otherwise NS_FALSE.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static bool
quic_conn_stream_map_empty(ConnCtx *cc)
{
    if (cc == NULL) {
        return NS_TRUE;
    } else if (cc->streams.numEntries == 0) { /* Tcl_HashTable field */
        /* Fast path: empty hash table */
        return NS_TRUE;
    } else {
        Tcl_HashSearch search;
        Tcl_HashEntry *e = Tcl_FirstHashEntry(&cc->streams, &search);

        while (e) {
            StreamCtx *sc = (StreamCtx *)Tcl_GetHashValue(e);

            if (sc != NULL && quic_stream_keeps_conn_alive(sc)) {
                return NS_FALSE; /* found a live request stream */
            }
            e = Tcl_NextHashEntry(&search);
        }
        return NS_TRUE;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * quic_conn_can_be_freed_postloop --
 *
 *      Determine whether a QUIC connection can be safely freed after
 *      the event loop completes. The function checks that the TLS
 *      handshake has finished, all HTTP/3 streams are closed, and both
 *      sides have completed a clean shutdown (SSL_SENT_SHUTDOWN and
 *      SSL_RECEIVED_SHUTDOWN).
 *
 * Results:
 *      Returns NS_TRUE if the connection is fully shut down and has no
 *      open streams; otherwise returns NS_FALSE.
 *
 * Side effects:
 *      Logs a diagnostic message when a connection becomes eligible for
 *      cleanup.
 *
 *----------------------------------------------------------------------
 */
static bool quic_conn_can_be_freed_postloop(SSL *conn, ConnCtx *cc)
{
    if (!SSL_is_init_finished(conn)) {
        /* Never free pre-handshake */
        return NS_FALSE;

    }  else if (cc->streams.numEntries != 0) {
        /* If any stream contexts exist, stay alive */
        return NS_FALSE;
    } else {
        int sd = SSL_get_shutdown(conn);
        bool both_shutdown    = (sd & SSL_SENT_SHUTDOWN) && (sd & SSL_RECEIVED_SHUTDOWN);
        bool no_open_streams  = quic_conn_stream_map_empty(cc);

        if (both_shutdown && no_open_streams) {
            Ns_Log(Ns_LogQuicDebug,
                   "H3 quic_conn_can_be_freed_postloop conn %p sd=%x"
                   " entries=%" PRITcl_Size " init=%d",
                   (void *)conn, sd, cc->streams.numEntries,
                   SSL_is_init_finished(conn));
        }
        return both_shutdown && no_open_streams;
    }
}



/* QUIC Utilities */
/*
 *----------------------------------------------------------------------
 *
 * quic_udp_set_rcvbuf --
 *
 *      Configure the receive buffer size (SO_RCVBUF) for a UDP socket
 *      used by the QUIC listener or transport thread. This helps tune
 *      performance for high-throughput or high-concurrency QUIC traffic.
 *
 *      The function sets the kernel receive buffer size to the requested
 *      value and then queries it back via getsockopt() to report the
 *      effective value (some platforms may double or clamp it).
 *
 * Arguments:
 *      fd            - File descriptor of the UDP socket.
 *      rcvbuf_bytes  - Desired SO_RCVBUF size in bytes; if 0, the kernel
 *                      default is left unchanged.
 * Results:
 *      None.
 *
 * Side effects:
 *      May adjust the kernel receive buffer size for the socket.
 *      Logs both the requested and actual buffer sizes for diagnostics.
 *
 *----------------------------------------------------------------------
 */
static void
quic_udp_set_rcvbuf(int fd, size_t rcvbuf_bytes)
{
    /* rcvbuf_bytes == 0 means: leave kernel default */
    if (rcvbuf_bytes > 0) {
        size_t    size = rcvbuf_bytes, got = 0;
        socklen_t glen = (socklen_t)sizeof(got);

        if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, (socklen_t)sizeof(size)) != 0) {
            Ns_Log(Warning, "udp(fd=%d): setsockopt(SO_RCVBUF=%ld) failed: %s",
                   fd, size, strerror(errno));
        }
        if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &got, &glen) == 0) {
            Ns_Log(Ns_LogQuicDebug, "udp(fd=%d): SO_RCVBUF requested=%ld, actual=%ld",
                   fd, size, got);
        }
    }
}

/*
 *----------------------------------------------------------------------
 *
 * quic_udp_set_sndbuf --
 *
 *      Configure the send buffer size (SO_SNDBUF) for a UDP socket
 *      used by the QUIC listener or transport thread. This helps tune
 *      performance for high-throughput or high-concurrency QUIC traffic.
 *
 *      The function sets the kernel send buffer size to the requested
 *      value and then queries it back via getsockopt() to report the
 *      effective value (some platforms may double or clamp it).
 *
 * Arguments:
 *      fd            - File descriptor of the UDP socket.
 *      sndbuf_bytes  - Desired SO_SNDBUF size in bytes; if 0, the kernel
 *                      default is left unchanged.
 * Results:
 *      None.
 *
 * Side effects:
 *      May adjust the kernel send buffer size for the socket.
 *      Logs both the requested and actual buffer sizes for diagnostics.
 *
 *----------------------------------------------------------------------
 */
static void
quic_udp_set_sndbuf(int fd, size_t sndbuf_bytes)
{
    /* sndbuf_bytes == 0 means: leave kernel default */
    if (sndbuf_bytes > 0) {
        int       size = (int)sndbuf_bytes, got = 0;
        socklen_t glen = (socklen_t)sizeof(got);

        if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &got, &glen) != 0) {
            Ns_Log(Warning, "udp(fd=%d): getsockopt(SO_SNDBUF) failed: %s",
                   fd, strerror(errno));

        } else if (got < size) {
            Ns_Log(Warning, "udp(fd=%d): SO_SNDBUF requested=%d, effective=%d",
                   fd, size, got);

        } else {
            Ns_Log(Ns_LogQuicDebug,"udp(fd=%d): SO_SNDBUF requested=%d, effective=%d",
                   fd, size, got);
        }
    }
}

/*
 *----------------------------------------------------------------------
 *
 * quic_varint_len / quic_varint_decode --
 *
 *      Helpers for decoding QUIC's variable-length integer format,
 *      as defined in RFC 9000 §16.  QUIC encodes integers in 1, 2, 4,
 *      or 8 bytes, with the length indicated by the top two bits of the
 *      first byte:
 *
 *          00xxxxxx - 1 byte
 *          01xxxxxx - 2 bytes
 *          10xxxxxx - 4 bytes
 *          11xxxxxx - 8 bytes
 *
 *      quic_varint_len() determines the encoded length from the first byte.
 *      quic_varint_decode() parses and reconstructs the full integer value
 *      from the given byte buffer, returning (uint64_t)-1 if incomplete.
 *
 * Arguments:
 *      b0 - First byte of the encoded integer (for quic_varint_len).
 *      p  - Pointer to the encoded byte sequence (for quic_varint_decode).
 *      n  - Number of bytes available in the buffer.
 *
 * Results:
 *      quic_varint_len() returns the number of bytes required to represent
 *      the value.
 *      quic_varint_decode() returns the decoded integer, or (uint64_t)-1
 *      if the buffer does not contain enough bytes.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static size_t quic_varint_len(uint8_t b0) {
    switch (b0 >> 6) {
    case 0: return 1;
    case 1: return 2;
    case 2: return 4;
    default: return 8;
    }
}

static uint64_t quic_varint_decode(const uint8_t *p, size_t n) {
    size_t l = quic_varint_len(p[0]);
    uint64_t v = 0;

    if (l > n) return (uint64_t)-1;  // incomplete
    if (l == 1) return p[0] & 0x3f;
    if (l == 2) return ((uint64_t)(p[0] & 0x3f) << 8) | p[1];
    if (l == 4) return ((uint64_t)(p[0] & 0x3f) << 24) |
                    ((uint64_t)p[1] << 16) |
                    ((uint64_t)p[2] << 8) |
                    ((uint64_t)p[3]);
    // l == 8
    v  = ((uint64_t)(p[0] & 0x3f) << 56);
    v |= ((uint64_t)p[1] << 48) | ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32)
        | ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) | ((uint64_t)p[6] << 8) | p[7];
    return v;
}

/*
 *----------------------------------------------------------------------
 *
 * quic_sid_to_stream --
 *
 *      Resolve a QUIC stream ID to its associated SSL stream object
 *      within the given connection context. This function maps both
 *      known unidirectional control streams (control, QPACK encoder/
 *      decoder) and dynamically created bidirectional request streams.
 *
 *      The lookup first checks the cached well-known stream IDs stored
 *      in the connection context, then falls back to querying the
 *      StreamCtx table for dynamically allocated streams.
 *
 * Arguments:
 *      cc  - Connection context containing QUIC stream mappings.
 *      sid - Stream ID to look up.
 *
 * Results:
 *      Returns the corresponding SSL* stream object if found,
 *      or NULL if no attached stream matches the ID.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static SSL *quic_sid_to_stream(ConnCtx *cc, uint64_t sid)
{
    SSL *stream =
        sid == cc->h3ssl.cstream_id ? cc->h3ssl.cstream :
        sid == cc->h3ssl.pstream_id ? cc->h3ssl.pstream :
        sid == cc->h3ssl.rstream_id ? cc->h3ssl.rstream :
        sid == cc->client_qpack_enc_sid ? cc->client_qpack_enc_ssl :
        sid == cc->client_qpack_dec_sid ? cc->client_qpack_dec_ssl :
        NULL;
    if (stream == NULL) {
        StreamCtx *sc = StreamCtxGet(cc, (int64_t)sid, 0);

        stream = sc != NULL && sc->pidx != (size_t)-1 ? sc->ssl : NULL;
    }
    return stream;
}

/*
 *----------------------------------------------------------------------
 *
 * quic_conn_clear_stream_cache --
 *
 *      Discard cached references to a detached control or QPACK stream.
 *      The deferred cleanup list keeps ownership of the SSL object.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Clears the matching pointer and stream ID in the connection.
 *
 *----------------------------------------------------------------------
 */
static void
quic_conn_clear_stream_cache(ConnCtx *cc, const SSL *stream)
{
    if (cc->h3ssl.cstream == stream) {
        cc->h3ssl.cstream = NULL;
        cc->h3ssl.cstream_id = UINT64_MAX;
    } else if (cc->h3ssl.pstream == stream) {
        cc->h3ssl.pstream = NULL;
        cc->h3ssl.pstream_id = UINT64_MAX;
    } else if (cc->h3ssl.rstream == stream) {
        cc->h3ssl.rstream = NULL;
        cc->h3ssl.rstream_id = UINT64_MAX;
    } else if (cc->client_control_ssl == stream) {
        cc->client_control_ssl = NULL;
        cc->client_control_sid = UINT64_MAX;
    } else if (cc->client_qpack_enc_ssl == stream) {
        cc->client_qpack_enc_ssl = NULL;
        cc->client_qpack_enc_sid = UINT64_MAX;
    } else if (cc->client_qpack_dec_ssl == stream) {
        cc->client_qpack_dec_ssl = NULL;
        cc->client_qpack_dec_sid = UINT64_MAX;
    }
}

/* QUIC Event handling & dispatch */
/*
 *----------------------------------------------------------------------
 *
 * quic_conn_handle_ic --
 *
 *      Accept and initialize incoming QUIC connections on a listening
 *      socket. This function is invoked by the UDP driver thread when
 *      OpenSSL's QUIC server detects new connection attempts. For each
 *      accepted connection, it performs the following steps:
 *
 *        1. Accepts the QUIC connection via SSL_accept_connection().
 *        2. Creates a new ConnCtx object to represent the connection and
 *           associates it with both the Ns_Sock and SSL connection.
 *        3. Initializes a new nghttp3 server instance and default
 *           HTTP/3 settings for the connection.
 *        4. Configures OpenSSL to accept all incoming QUIC streams
 *           (control and request streams).
 *        5. Registers the connection in the pollset for event-driven I/O.
 *        6. Starts the QUIC handshake via SSL_do_handshake().
 *
 *      If any step fails (e.g., allocation, handshake, or nghttp3 setup),
 *      the function cleans up the connection context and frees the SSL
 *      handle.
 *
 * Arguments:
 *      listener_ssl - The OpenSSL QUIC listener handle that accepted
 *                     the new connection.
 *      drvPtr       - Pointer to the UDP driver, used to retrieve
 *                     the TLS configuration and socket interface.
 *
 * Results:
 *      None.  New connections are registered into the pollset on success.
 *
 * Side effects:
 *      May allocate a new ConnCtx, create associated nghttp3 state,
 *      modify pollset state, and log detailed diagnostic output.
 *
 *----------------------------------------------------------------------
 */
static void quic_conn_handle_ic(SSL *listener_ssl, Driver *drvPtr) {
    NsTLSConfig *dc = drvPtr->arg;

    for (;;) {
        nghttp3_settings settings;
        ConnCtx         *cc;
        SSL             *conn = SSL_accept_connection(listener_ssl, 0);

        Ns_Log(Ns_LogQuicDebug, "[%lld] H3 quic_conn_handle_ic gets conn %p from listener_ssl %p",
               (long long)dc->iter, (void*)conn, (void*) listener_ssl);

        if (conn == NULL) {
            /*
             * No more pending connections.
             */
            break;
        }

        SSL_set_app_data(conn, dc);

        /*
         * Create the connection context. Incoming request streams obtain
         * their own Ns_Sock instances when they are registered.
         */
        cc = ConnCtxNew(dc, conn);
        if (cc == NULL) {
            Ns_Log(Error, "could no allocate H3 ConnCtx");
            SSL_free(conn);
            break;
        }
        SSL_set_ex_data(conn, dc->u.h3.cc_idx, cc);

        if (Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
            uint64_t domain_flags = 0u;

            SSL_get_domain_flags(conn, &domain_flags);
            Ns_Log(Ns_LogQuicDebug, "[%lld] H3 SockAccept can associate with cc %p domain flags 0x%llx",
                   (long long)dc->iter, (void*)cc, (long long unsigned int)domain_flags);
        }

        /*
         * Initialize nghttp3 server on that new connection.
         */
        nghttp3_settings_default(&settings);
        settings.max_field_section_size = 16 * 1024;  // 16KB
        /*
         * Keep dynamic request-header decoding disabled. The legacy
         * reset callback is handled when the request stream read returns;
         * it cannot be raised by unblocking that request on a QPACK read.
         */
        settings.qpack_max_dtable_capacity = 0u;
        settings.qpack_blocked_streams = 0u;

        Ns_Log(Ns_LogQuicDebug, "[%lld] H3 quic_conn_handle_ic settings"
               " qpack_max_dtable_capacity %lu"
               " qpack_blocked_streams %lu"
               " max_field_section_size %llu",
               (long long)dc->iter,
               settings.qpack_max_dtable_capacity,
               settings.qpack_blocked_streams,
               (long long)settings.max_field_section_size);

        if (nghttp3_conn_server_new(&cc->h3conn, &h3_callbacks,
                                    &settings, nghttp3_mem_default(),
                                    cc) != 0) {
            Ns_Log(Error, "could not create H3 nghttp3 server connection");
            ns_free(cc);
            SSL_free(conn);
            continue;
        }

        cc->client_max_bidi_streams = 100; // initial max number of client bidi streams
        nghttp3_conn_set_max_client_streams_bidi(cc->h3conn, cc->client_max_bidi_streams);

        /*
         * Tell OpenSSL to accept *all* incoming QUIC streams
         */
        OSSL_TRY(SSL_set_incoming_stream_policy(conn,
                                                SSL_INCOMING_STREAM_POLICY_ACCEPT,
                                                0 /* application error code on reject */));

        /* 4) Finally, add it into active-connection list so Recv/Send see it */
        /*
         * Do not register OSB/OSU unconditionally. These events indicate
         * readiness to create locally initiated streams and are level-triggered,
         * so they may remain asserted while stream credit is available and cause
         * SSL_poll() to return repeatedly.
         *
         * OpenSSL's reference poll server enables these events only while the
         * application has a pending request to create an outbound stream.
         * NaviServer registers ISB/ISU here. The required local streams
         * are created with SSL_STREAM_FLAG_ADVANCE after handshake
         * completion, so OSB/OSU are never required.
         */
        PollsetAddConnection(dc, conn,
                             SSL_POLL_EVENT_ISB | SSL_POLL_EVENT_ISU);

        Ns_Log(Ns_LogQuicDebug, "[%lld] H3 accept_connection cc->h3ssl.conn %p ex_data %p",
               (long long)dc->iter, (void*)cc->h3ssl.conn,
               dc?(void*)SSL_get_ex_data(cc->h3ssl.conn, dc->u.h3.cc_idx):0);
        //log_local_cert(dc, conn, "in quic_conn_handle_ic");

        // After creating ConnCtx and nghttp3_conn_server_new():
        OSSL_TRY(SSL_set_accept_state(conn));  // Explicitly set server mode

        // Set handshake to manual mode
        OSSL_TRY(SSL_set_mode(conn, SSL_MODE_AUTO_RETRY));

        /*
         * Start the handshake once. SSL_poll() subsequently drives OpenSSL's
         * network and timer processing. Handshake completion is detected
         * independently of outgoing-stream capacity events.
         */
        {
            int hs_result = quic_conn_drive_handshake(dc, conn);

            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] H3 initial handshake for conn %p -> %d",
                   (long long)dc->iter, (void *)conn, hs_result);

            if (hs_result == 1) {
                if (quic_conn_finish_handshake(cc) < 0) {
                    PollsetMarkDead(
                                    cc, conn,
                                    "post-handshake HTTP/3 setup failed");
                }
            } else if (hs_result < 0) {
                PollsetMarkDead(cc, conn, "IC handshake failed");
            }
        }

        // if we break here, we get accept a single connection
        break;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * quic_conn_handle_e --
 *
 *      Handle QUIC connection-level error and shutdown events reported
 *      by the OpenSSL QUIC pollset. This function interprets event flags
 *      such as EC (error condition), ECD (definitive connection death),
 *      and ER/EW (read/write error hints) to decide whether the connection
 *      should be torn down or remain active.
 *
 *      On EC or ECD, the connection is considered irrecoverable and is
 *      shut down immediately via quic_conn_enter_shutdown().
 *      On ER/EW, the function first drives any pending internal state
 *      transitions with SSL_handle_events(), then checks whether the
 *      connection can safely be freed using quic_conn_can_be_freed().
 *
 * Arguments:
 *      cc      - Connection context for the QUIC session.
 *      conn    - OpenSSL QUIC connection object.
 *      revents - Pollset event mask indicating which error events occurred.
 *
 * Results:
 *      Returns NS_TRUE if the connection is definitively closed and should
 *      not be processed further; NS_FALSE otherwise.
 *
 * Side effects:
 *      May trigger connection shutdown and free associated streams or
 *      state if fatal events are detected. Logs all significant state
 *      transitions and OpenSSL error details.
 *
 *----------------------------------------------------------------------
 */
static bool quic_conn_handle_e(ConnCtx *cc, SSL *conn, uint64_t revents)
{
    NsTLSConfig *dc = cc->dc;

    if (revents & SSL_POLL_EVENT_EC) {
        unsigned long err = ERR_peek_error();
        if (err) {
            char buf[120];
            ERR_error_string_n(err, buf, sizeof(buf));
            Ns_Log(Error, "[%lld] EC QUIC connection error: %s", (long long)dc->iter, buf);
        }
        /* Treat EC as fatal for our pollset: tear down once */
        quic_conn_enter_shutdown(cc, "EC", 0u);
        return NS_TRUE; /* caller should skip further handling */
    }

    if (revents & SSL_POLL_EVENT_ECD) {
        /* Definitive connection death */
        quic_conn_enter_shutdown(cc, "ECD", 0u);
        return NS_TRUE;
    }

    if (revents & (SSL_POLL_EVENT_ER | SSL_POLL_EVENT_EW)) {
        /* Drive timers/state; then decide if we can/should tear down */
        int rv = SSL_handle_events(conn);
        Ns_Log(Ns_LogQuicDebug, "[%lld] SSL_handle_events in quic_conn_handle_e conn %p => %d",
               (long long)dc->iter, (void*)conn, rv);

        /* If OpenSSL reports the connection closed, our heuristic says so, close. */
        if (quic_conn_can_be_freed(conn, revents, cc)) {
            quic_conn_enter_shutdown(cc, "ER/EW->closed", 0u);
            return NS_TRUE;
        }
        /* Otherwise, keep the conn item; ER/EW alone aren't fatal. */
    }

    return NS_FALSE;
}

/*
 *----------------------------------------------------------------------
 *
 * quic_stream_handle_e --
 *
 *      Handle stream-level error and shutdown events for an HTTP/3 stream
 *      running over QUIC. This function interprets OpenSSL pollset error
 *      flags (ER, EW) for individual streams, performs cleanup of closed
 *      read/write sides, and updates polling interest accordingly.
 *
 *      When the read side signals an error (ER), the function attempts to
 *      drain pending data via h3_stream_drain() - which internally calls
 *      SSL_read_ex() and forwards received frames to nghttp3. If the stream
 *      reaches EOF or a fatal error, it is marked dead in the pollset.
 *
 *      When the write side is closed or encounters EW, the stream's write
 *      interest is disarmed to avoid redundant polling. If both read and
 *      write sides are no longer active, the stream is marked dead entirely.
 *
 * Arguments:
 *      cc            - Connection context owning the stream.
 *      stream        - OpenSSL QUIC stream object.
 *      sid           - QUIC stream ID.
 *      revents       - Pollset event mask containing error bits.
 *      current_mask  - Current active pollset mask for this stream.
 *
 * Results:
 *      Returns NS_TRUE if the stream has been fully removed (no longer active),
 *      or NS_FALSE if it remains valid but with reduced polling interest.
 *
 * Side effects:
 *      May update pollset event masks, call nghttp3 drain handlers,
 *      mark streams as dead, and emit detailed diagnostic logs.
 *
 *----------------------------------------------------------------------
 */
static bool quic_stream_handle_e(ConnCtx *cc, SSL *stream, uint64_t sid,
                                 uint64_t revents, uint64_t current_mask)
{
    NsTLSConfig *dc = cc->dc;
    StreamCtx   *sc = SSL_get_ex_data(stream, dc->u.h3.sc_idx);
    bool         removed = NS_FALSE;
    int          rs, ws;
    const char  *wStateString;

    /* Read-side exception: try to drain once. Treat ER similar to R. */
    if (revents & SSL_POLL_EVENT_ER) {
        H3DrainResultCode dr = h3_stream_drain(cc, stream, sid, "handle E flags");   /* does SSL_read_ex(), feeds nghttp3 */

        if (dr == DRAIN_ERROR) {
            if (sc != NULL) {
                StreamCtxIoReset(sc);
            }
            PollsetMarkDead(cc, stream, "stream ER");
            return NS_TRUE;                /* caller should skip further handling */

        } else if (dr == DRAIN_EOF) {
            if (sc != NULL && sc->kind == H3_KIND_BIDI_REQ) {
                /*
                 * EOF closes only the request/read half of a bidirectional
                 * stream. Keep the response/write half registered and alive.
                 */
                H3_IO_SET(sc, H3_IO_RX_FIN);
                PollsetDisableRead(dc, stream, sc, "event ER, EOF");
                cc->wants_write = NS_TRUE;
                if (h3_stream_maybe_finalize(sc, "ER: EOF")) {
                    return NS_TRUE;
                }
            } else {
                if (sc != NULL) {
                    StreamCtxUnregister(sc);
                }
                PollsetMarkDead(cc, stream, "stream ER EOF");
                return NS_TRUE;
            }
        }
    }
    ws = SSL_get_stream_write_state(stream);
    rs = SSL_get_stream_read_state(stream);
    wStateString = ossl_quic_stream_state_str(ws);

    if (ws == SSL_STREAM_STATE_RESET_LOCAL
        || ws == SSL_STREAM_STATE_RESET_REMOTE) {

        Ns_Log(Ns_LogQuicDebug,
               "[%lld] H3[%llu] retiring stream with write state %s",
               (long long)dc->iter,
               (unsigned long long)sid,
               wStateString);

        if (sc != NULL) {
            StreamCtxIoReset(sc);

            /*
             * Prevent nghttp3 from offering further response data for a
             * reset request stream.
             */
            if (cc->h3conn != NULL) {
                nghttp3_conn_shutdown_stream_write(cc->h3conn, (int64_t)sid);
            }
        }

        PollsetMarkDead(cc, stream, wStateString);
        return NS_TRUE;
    }

    /* Write-side exception or closed write side: stop polling for W. */
    if ((revents & SSL_POLL_EVENT_EW) || ws != SSL_STREAM_STATE_OK) {
        if (current_mask & SSL_POLL_EVENT_W) {
            (void)PollsetUpdateEvents(dc, stream, sc,
                                      /*set=*/0,
                                      /*clear=*/SSL_POLL_EVENT_W,
                                      "quic_stream_handle_e");
        }
        /* Not removed; just disarmed W */
    }

    /* Optional: if both sides are closed, drop the stream even if drain was idle. */
    if (rs != SSL_STREAM_STATE_OK && ws != SSL_STREAM_STATE_OK) {
        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%llu] ER/EW both sides are closed rs=%s ws=%s io=%u seen_io=%u kind=%s",
               (long long)dc->iter, (long long)sid,
               ossl_quic_stream_state_str(rs), wStateString,
               (unsigned)(sc ? StreamCtxIoState(sc) : 0),
               (unsigned)(sc ? sc->seen_io  : 0),
               (sc ? H3StreamKind_str(sc->kind) : "no-ctx"));
        if (sc != NULL) {
            StreamCtxIoSet(sc, H3_IO_TX_FIN);
            SharedSendWakeBlocked(&sc->sh);
        }
        PollsetMarkDead(cc, stream, "stream ER|EW, both sides closed");
        return NS_TRUE;
    }

    /* Optional trace for diagnostics */
    if (revents & (SSL_POLL_EVENT_ER | SSL_POLL_EVENT_EW)) {
        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%llu] ER/EW handled: rs=%s ws=%s io=%u seen_io=%u kind=%s",
               (long long)dc->iter, (long long)sid,
               ossl_quic_stream_state_str(rs), wStateString,
               (unsigned)(sc ? StreamCtxIoState(sc) : 0),
               (unsigned)(sc ? sc->seen_io  : 0),
               (sc ? H3StreamKind_str(sc->kind) : "no-ctx"));
    }

    return removed;
}


/*
 *----------------------------------------------------------------------
 *
 * quic_stream_handle_r --
 *
 *      Handle read-side (R) events for a single HTTP/3 QUIC stream.
 *      This function drains incoming data from the OpenSSL QUIC stream,
 *      feeds it into nghttp3 for header/body processing, updates the
 *      per-stream state machine, and decides whether the stream remains
 *      active or should be torn down.
 *
 *      The function:
 *        * Validates stream ID and context.
 *        * Calls h3_stream_drain() to consume available data and update
 *          nghttp3.
 *        * Reacts to EOF or reset events by marking the stream closed,
 *          unregistering it, or disarming read polling.
 *        * For client-initiated bidirectional streams (H3_KIND_BIDI_REQ),
 *          dispatches finished requests to the application when the
 *          receive side becomes ready (H3_IO_REQ_READY).
 *        * Triggers write readiness when a read produces progress or when
 *          response data might be generated.
 *        * Frees the stream entirely when both halves are finished or reset.
 *
 * Arguments:
 *      cc      - Connection context that owns the stream.
 *      stream  - OpenSSL QUIC stream object ready for reading.
 *
 * Results:
 *      Returns NS_TRUE if the stream has been fully closed and removed from
 *      the pollset; NS_FALSE if it remains active.
 *
 * Side effects:
 *      May perform I/O through SSL_read_ex(), update nghttp3 state,
 *      disable polling on completed halves, unregister stream contexts,
 *      and log detailed read-path state transitions.
 *
 *----------------------------------------------------------------------
 */
static bool
quic_stream_handle_r(ConnCtx *cc, SSL *stream)
{
    NsTLSConfig *dc = cc->dc;
    int64_t      sid = (int64_t)SSL_get_stream_id(stream);

    /* Resolve StreamCtx (defensive  -  keeps semantics identical to inline block) */
    StreamCtx *sc = SSL_get_ex_data(stream, dc->u.h3.sc_idx);

    if (sid < 0) {
        Ns_Log(Error, "[%lld] H3[?] R: invalid stream id; resetting",
               (long long)dc->iter);
        PollsetMarkDead(cc, stream, "invalid sid on read");
        return NS_TRUE; /* slot is dead */
    }

    if (sc == NULL) {
        int st = SSL_get_stream_type(stream); /* defensive info only */

        Ns_Log(Error, "[%lld] H3[%lld] R: missing StreamCtx (type=%d); resetting stream",
               (long long)dc->iter, (long long)sid, st);

        /* Remove from pollset and free the orphaned SSL* */
        PollsetMarkDead(cc, stream, "missing sc on read");
        return NS_TRUE; /* slot is dead */
    }
    NS_TA_ASSERT_HELD(cc, affinity);

    /* Drain readable data into hold/buffers and drive nghttp3 */
    {
        H3DrainResultCode dr = h3_stream_drain(cc, stream, (uint64_t)sid, "processing R");

        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] R h3_stream_drain kind %s leads to io_state %.2x"
               " drain result %s",
               (long long)dc->iter, (long long)sid, H3StreamKind_str(sc->kind),
               StreamCtxIoState(sc), H3DrainResultCode_str(dr));

        /* If a client BIDI request became ready, dispatch it now. */
        if (dr != DRAIN_ERROR
            && sc->kind == H3_KIND_BIDI_REQ
            && H3_IO_HAS(sc, H3_IO_REQ_READY)
            && !(H3_IO_HAS(sc, H3_IO_REQ_DISPATCHED))) {
            Ns_ReturnCode result;

            Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] SSL_handle_events in poll event R -> DISPATCH",
                   (long long)dc->iter, (long long)sid);
            result = SockDispatchFinishedRequest(sc);

            if (result == NS_OK) {
                H3_IO_CLEAR(sc, H3_IO_REQ_READY);

            } else if (result != NS_TIMEOUT) {
                Ns_Log(Warning, "[%lld] H3[%lld] dispatch failed",
                       (long long)dc->iter, (long long)sid);
            }
        }

        switch (dr) {
        case DRAIN_PROGRESS:
            /* Read progressed; writer might have control frames/body to send */
            cc->wants_write = NS_TRUE;
            sc->seen_io     = NS_TRUE;
            break;

        case DRAIN_EOF:    /* peer sent FIN on read half */
        case DRAIN_CLOSED: /* treat as read-half closed for our state machine */
            H3_IO_SET(sc, H3_IO_RX_FIN);

            if (sc->kind == H3_KIND_BIDI_REQ) {
                /* Keep BIDI alive for TX; stop polling R on this stream */
                PollsetDisableRead(dc, stream, sc, "event R, EOF|closed");
                cc->wants_write = NS_TRUE;  /* response headers/data may be ready */
                (void)h3_stream_maybe_finalize(sc, "R: EOF");
            } else {
                /* Client UNI: safe to tear down immediately */
                StreamCtxUnregister(sc);
                PollsetMarkDead(cc, stream, "uni read complete");
                return NS_TRUE; /* slot is dead */
            }
            break;

        case DRAIN_ERROR:
            StreamCtxIoReset(sc);

            StreamCtxUnregister(sc);
            PollsetMarkDead(cc, stream, "stream error");
            return NS_TRUE; /* slot is dead */

        case DRAIN_NONE:
        default:
            break;
        }
    }

    /* Finalize if both halves done or reset */
    if (h3_stream_can_free(sc)) {
        PollsetMarkDead(cc, stream, "stream both halves done");
        return NS_TRUE; /* slot is dead */
    }

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] R post-drain io_state %.2x",
           (long long)dc->iter, (long long)sid, StreamCtxIoState(sc));

    return NS_FALSE; /* keep slot */
}

/*
 *----------------------------------------------------------------------
 *
 * DStringAppendSslPollEventFlags --
 *
 *      Produce a human-readable, '|'-separated representation of an
 *      SSL_POLL_EVENT_* bitmask and append it to the specified Tcl_DString.
 *      This helper is primarily used for diagnostic logging of QUIC/SSL
 *      pollset event masks.
 *
 *      Each known event bit (e.g., SSL_POLL_EVENT_R, SSL_POLL_EVENT_W,
 *      SSL_POLL_EVENT_EC, etc.) is mapped to a short label such as
 *      "R", "W", or "EC". If no bits are set, the string "NONE" is appended.
 *
 * Results:
 *      Returns the internal C string pointer (dsPtr->string) after appending
 *      the decoded flag labels.
 *
 * Side effects:
 *      Extends the Tcl_DString with the formatted flag list.
 *      Intended for logging and debugging only - not for parsing.
 *
 *----------------------------------------------------------------------
 */
static char *
DStringAppendSslPollEventFlags(Tcl_DString *dsPtr, uint64_t flags)
{
    int count = 0;
    /* map each SSL_POLL_EVENT_* bit to its label */
    static const struct {
        uint64_t flag;
        const char *label;
    } options[] = {
        { SSL_POLL_EVENT_F,   "F"   },
        { SSL_POLL_EVENT_EL,  "EL"  },
        { SSL_POLL_EVENT_EC,  "EC"  },
        { SSL_POLL_EVENT_ECD, "ECD" },
        { SSL_POLL_EVENT_ER,  "ER"  },
        { SSL_POLL_EVENT_EW,  "EW"  },
        { SSL_POLL_EVENT_R,   "R"   },
        { SSL_POLL_EVENT_W,   "W"   },
        { SSL_POLL_EVENT_IC,  "IC"  },
        { SSL_POLL_EVENT_ISB, "ISB" },
        { SSL_POLL_EVENT_ISU, "ISU" },
        { SSL_POLL_EVENT_OSB, "OSB" },
        { SSL_POLL_EVENT_OSU, "OSU" },
    };

    NS_NONNULL_ASSERT(dsPtr != NULL);

    for (size_t i = 0; i < sizeof(options)/sizeof(options[0]); i++) {
        if (flags & options[i].flag) {
            if (count > 0) {
                Tcl_DStringAppend(dsPtr, "|", 1);
            }
            Tcl_DStringAppend(dsPtr, options[i].label, TCL_INDEX_NONE);
            count++;
        }
    }

    if (count == 0) {
        /* no bits set */
        Tcl_DStringAppend(dsPtr, "NONE", TCL_INDEX_NONE);
    }

    return dsPtr->string;
}

/*======================================================================
 * Function Implementations: HTTP/3 connection-level scheduling
 *======================================================================
 */

/*
 *----------------------------------------------------------------------
 *
 * h3_conn_write_step --
 *
 *      Drive one HTTP/3 (nghttp3) -> QUIC (OpenSSL) transmit pass for a
 *      single connection. This function:
 *        - Drains per-stream "resume" notifications and (re)submits headers
 *          or resumes streams in nghttp3 as needed.
 *        - Pulls the next writable stream and payload vectors from
 *          nghttp3 via nghttp3_conn_writev_stream().
 *        - Maps the nghttp3 stream ID to its SSL* and writes each vector
 *          with SSL_write_ex2(), handling SSL_ERROR_WANT_* and protocol
 *          exceptions (STOP_SENDING, send-only, shutdown, etc.).
 *        - Marks offsets as consumed in nghttp3, concludes streams (FIN)
 *          when appropriate, and advances per-stream state (io_state).
 *        - Enables/disables POLLOUT per stream based on pending data or
 *          WANT_* conditions, and calls SSL_handle_events() to flush
 *          per-stream and connection-level timers/acks/coalesced frames.
 *        - Reaps streams which are finished or reset, and may mark the
 *          connection as closing on protocol shutdown conditions.
 *
 * Results:
 *      Returns NS_TRUE when body data remains after the per-stream
 *      service limit and another local write pass should be scheduled.
 *      Returns NS_FALSE otherwise; stream readiness and WANT_* conditions
 *      are handled through the pollset.
 *
 * Side effects:
 *      - Modifies nghttp3 connection/stream state (offsets, FIN, shutdown).
 *      - Updates StreamCtx fields (io_state, seen_io, wants_write, etc.).
 *      - Enables/disables POLLOUT on individual streams in the pollset.
 *      - May call PollsetMarkDead() to remove finished/reset streams.
 *      - May set cc->connection_state to closing on protocol shutdown.
 *      - Calls SSL_handle_events() on streams and the connection to drive
 *        QUIC packetization, timers, and acknowledgements.
 *
 * Notes:
 *      - Skips work if the connection is already entering shutdown or if
 *        SSL_get_shutdown(conn) is nonzero.
 *      - Handles zero-length FINs produced by nghttp3 (no payload vectors).
 *      - Uses a conservative policy: on WRITE errors (other than WANT_*),
 *        logs details and schedules another pass or tears down as needed.
 *
 *----------------------------------------------------------------------
 */
static bool
h3_conn_write_step(ConnCtx *cc)
{
    nghttp3_vec    vecs[WRITE_STEP_MAX_VEC];
    nghttp3_ssize  nvec;
    int64_t        sid = -1;
    int            fin = 0;
    bool           did_progress     = NS_FALSE;  /* any bytes written or FIN concluded */
    bool           need_local_retry = NS_FALSE;
    NsTLSConfig   *dc = cc->dc;
    NsTLSH3Config *h3;

    assert(dc != NULL);
    h3 = &dc->u.h3;

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3 h3_conn_write_step called", (long long)dc->iter);

    /* Don't write when we're closing/closed at our layer */
    if (cc->connection_state != 0) {
        Ns_Log(Ns_LogQuicDebug, "[%lld] H3 write: cc closing; skip", (long long)dc->iter);
        return NS_FALSE;
    }

    {
        Tcl_HashSearch  search;
        Tcl_HashEntry  *e;

        for (e = Tcl_FirstHashEntry(&cc->streams, &search);
             e != NULL;
             e = Tcl_NextHashEntry(&search)) {
            StreamCtx *sc = Tcl_GetHashValue(e);

            if (sc != NULL && StreamCtxIsBidi(sc)) {
                /* clear for all streams */
                Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] h3_conn_write_step: clear tx_served_this_step",
                       (long long)dc->iter, (long long)sc->quic_sid);
                sc->tx_served_this_step = NS_FALSE;
            }
        }
    }


    {
        int64_t sids[64];
        size_t  nres = 0u;

        if (SharedHasResumePending(&cc->shared)) {
            /*
             * Drain the resume ring and notify nghttp3 for the returned streams.
             */
            nres = SharedDrainResume(&cc->shared, sids, 64u);

            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] H3 drain-resume count=%zu",
                   (long long)cc->dc->iter, nres);
        }

        for (size_t i = 0; i < nres; ++i) {
            const int64_t sid = sids[i];
            StreamCtx    *ssc = StreamCtxGet(cc, sid, /*create*/ 0);
            bool          hdrs_submitted;

            if (ssc == NULL) {
                Ns_Log(Ns_LogQuicDebug,
                       "[%lld] H3[%lld] has no stream context",
                       (long long)cc->dc->iter,
                       (long long)sid);
                continue;
            }

            /*
             * The resume-ring entry has been consumed. Clear the coalescing
             * flag before processing it so another producer-side event can
             * enqueue a subsequent resume.
             */
            SharedResumeClear(&ssc->sh);

            if (!StreamCtxIsBidi(ssc)) {
                Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] has no BIDI stream context",
                       (long long)cc->dc->iter,
                       (long long)sid);
                continue;
            }

            /*
             * Drop resume requests for streams which have meanwhile been
             * detached from the pollset.
             */
            if (ssc->ssl == NULL
                || ssc->pidx >= PollsetCount(cc->dc)
                || h3->ssl_items.data[ssc->pidx] != ssc->ssl) {

                Ns_Log(Ns_LogQuicDebug,
                       "[%lld] H3[%lld] dropping resume for detached stream",
                       (long long)cc->dc->iter,
                       (long long)sid);
                continue;
            }

            /*
             * Process an abnormal producer termination before allowing nghttp3
             * to submit or resume response data.
             */
            {
                const SharedTxStatus status = SharedTxStatusRead(&ssc->sh);

                if (status.abort_requested) {
                    h3_stream_abort_response(ssc, NGHTTP3_H3_REQUEST_CANCELLED,
                                             "writer abort");
                    did_progress = NS_TRUE;
                    continue;
                }
            }

            /*
             * Submit newly published headers or consume a stale header-ready
             * notification for headers which were submitted concurrently.
             */
            if (SharedHdrsIsReady(&ssc->sh)) {
                const int rv = h3_stream_submit_ready_headers(ssc);

                if (rv != 0) {
                    if (nghttp3_err_is_fatal(rv)) {
                        quic_conn_enter_shutdown(cc,
                                                 "fatal response header submission failure", 0u);
                        return NS_TRUE;
                    }

                    h3_stream_abort_response(ssc, NGHTTP3_H3_INTERNAL_ERROR,
                                             "response header submission failed");
                    did_progress = NS_TRUE;
                    continue;
                }
            }

            /*
             * Submission may have changed the state, so load it afterward.
             */
            hdrs_submitted = Ns_AtomicUint32LoadRelaxed(&ssc->hdrs_submitted) != 0u;

            /*
             * Header submission may detach the stream.
             */
            if (ssc->pidx == (size_t)-1
                || ssc->ssl == NULL
                || ssc->pidx >= PollsetCount(cc->dc)
                || h3->ssl_items.data[ssc->pidx] != ssc->ssl) {

                Ns_Log(Ns_LogQuicDebug,
                       "[%lld] H3[%lld] dropping resume for detached stream",
                       (long long)cc->dc->iter,
                       (long long)sid);
                continue;
            }

            /*
             * If this stream uses a data reader (body or zero-length FIN
             * after headers), poke nghttp3 so it will call the read
             * callback.
             */
            if (hdrs_submitted) {
                int rv = nghttp3_conn_resume_stream(cc->h3conn, sid);

                if (rv != 0) {
                    Ns_Log(Ns_LogQuicDebug,
                           "[%lld] H3[%lld] nghttp3 resume returned %d (%s)",
                           (long long)cc->dc->iter,
                           (long long)sid,
                           rv, nghttp3_strerror(rv));
                }
            }

            Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] resume", (long long)cc->dc->iter, (long long)sids[i]);
        }

    }

    /* Don't start writes if QUIC conn already in TLS shutdown */
    ERR_clear_error();
    if (SSL_get_shutdown(cc->h3ssl.conn) != 0) {
        Ns_Log(Ns_LogQuicDebug, "[%lld] H3 write: conn already in shutdown; skip", (long long)dc->iter);
        return NS_FALSE;
    }

    for (;;) {
        bool       hit_want   = NS_FALSE, fin_concluded_by_write = NS_FALSE;
        SSL       *stream     = NULL;
        StreamCtx *sc         = NULL;
        int        write_state;

        sid = -1;
        nvec = nghttp3_conn_writev_stream(cc->h3conn, &sid, &fin, vecs, WRITE_STEP_MAX_VEC);

        if (Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
            Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] writev: rv=%ld %s fin=%d",
                   (long long)dc->iter, (long long)sid, (long)nvec,
                   nvec > 0 ? "OK" : nvec == 0 ? "NOTHING" : nghttp3_strerror((int)nvec),
                   fin);

            for (int i = 0; i < nvec; i++) {
                Ns_Log(Ns_LogQuicDebug,
                       "[%lld] H3[%lld] ... vec[%d] len %zu",
                       (long long)dc->iter,
                       (long long)sid,
                       i,
                       vecs[i].len);
            }
        }

        if (nvec <= 0) {
            if (sid >= 0 && fin) {
                /*
                 * Zero-length FIN (no payload vectors left)
                 */
                StreamCtx *zsc = StreamCtxGet(cc, sid, /*create*/0);

                if (zsc != NULL
                    && zsc->ssl != NULL
                    && zsc->pidx != (size_t)-1
                    && zsc->pidx < PollsetCount(dc)
                    && h3->ssl_items.data[zsc->pidx] == zsc->ssl) {
                    int ok = SSL_stream_conclude(zsc->ssl, 0);

                    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] writev: rv=%ld %s fin=%d -> SSL_stream_conclude -> %d",
                           (long long)dc->iter, (long long)sid, (long)nvec,
                           nvec > 0 ? "OK" : nvec == 0 ? "NOTHING" : nghttp3_strerror((int)nvec),
                           fin, ok);

                    if (ok == 1) {
                        uint32_t io_state, previous;

                        /*
                         * Inform nghttp3 that the zero-length final write was
                         * accepted by the QUIC transport.
                         */
                        (void)nghttp3_conn_add_write_offset(cc->h3conn, sid, 0u);

                        previous = Ns_AtomicUint32FetchOrRelaxed(&zsc->io_state, H3_IO_TX_FIN);
                        io_state = previous | H3_IO_TX_FIN;

                        /* SSL_stream_conclude() only queues a QUIC STREAM FIN; it may not produce an
                         * immediate per-stream kernel event to wake the poll loop. With a long poll
                         * timeout this can delay the final service pass (and reaping). We therefore set
                         * zsc->wants_write = NS_TRUE and PollsetEnableWrite() as a one-shot nudge so the
                         * writer promptly observes TX_FIN and empty queues and either PollsetMarkDead()
                         * if RX is finished, or disables W and leaves only R armed. This trims tail
                         * latency without spinning; a future connection-level "kick" or shorter timeout
                         * could make this nudge unnecessary.
                         */
                        zsc->wants_write = NS_TRUE;
                        PollsetEnableWrite(dc, zsc->ssl, zsc, "tx-fin");

                        {
                            /* If RX is already finished and queues are empty, reap now. */
                            SharedTxStatus status = SharedTxStatusRead(&zsc->sh);
                            bool rx_done = (io_state & H3_IO_RX_FIN) || zsc->eof_seen;
                            bool tx_done = (io_state & H3_IO_TX_FIN) && SharedTxStatusIsEmpty(&status);

                            if (rx_done && tx_done) {
                                PollsetMarkDead(cc, zsc->ssl, "finalize both-done");
                            }
                        }
                        did_progress = NS_TRUE;
                        continue;
                    }

                    {
                        int err = SSL_get_error(zsc->ssl, ok);
                        if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {
                            zsc->wants_write = NS_TRUE;
                            PollsetEnableWrite(dc, zsc->ssl, zsc, "tx fin WANT_*");

                            /*
                             * Wait for poll readiness. Do not immediately ask
                             * nghttp3 for the same zero-length FIN again.
                             */
                            break;

                        }

                        ERR_clear_error();
                        /*
                         * The transport cannot accept the FIN. Prevent nghttp3
                         * from scheduling this stream again.
                         */
                        nghttp3_conn_shutdown_stream_write(cc->h3conn, sid);

                        StreamCtxIoReset(zsc);

                        PollsetDisableWrite(dc, zsc->ssl, zsc, "tx fin fail->reset");
                        did_progress = NS_TRUE;
                        continue;
                    }
                }

                /*
                 * The HTTP/3 stream no longer has a corresponding transport
                 * stream, so prevent further nghttp3 scheduling.
                 */
                nghttp3_conn_shutdown_stream_write(cc->h3conn, sid);
                did_progress = NS_TRUE;
                continue;
            }

            if (nvec == 0) {
                h3_conn_clear_wants_write_if_idle(cc);
            }
            break;
        }

        stream = quic_sid_to_stream(cc, (uint64_t)sid);
        if (stream == NULL) {
            /*
             * No stream for this sid
             */
            h3_stream_skip_write_and_trim(cc, StreamCtxGet(cc, sid, 0), sid, vecs, (int)nvec, fin,
                                          "no SSL* for stream");
            did_progress = NS_TRUE;
            continue;
        }

        sc = SSL_get_ex_data(stream, h3->sc_idx);
        if (unlikely(sc == NULL)) {
            Ns_Log(Error, "[%lld] H3[%lld] write: registered stream has no context",
                   (long long)dc->iter, (long long)sid);
            quic_conn_enter_shutdown(cc, "stream context missing", NGHTTP3_H3_INTERNAL_ERROR);
            return NS_FALSE;
        }

        //Ns_Log(Ns_LogQuicDebug, "[%lld] H3 write map: nghttp3 sid=%lld -> ssl %p (sid=%llu) kind=%s",
        //       (long long)dc->iter, (long long)sid, (void*)stream, (uint64_t)SSL_get_stream_id(stream),
        //       sc ? H3StreamKind_str(sc->kind) : "no-ctx");

        if (sc != NULL && sc->transport_blocked) {
            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] H3[%lld] nghttp3 selected transport-blocked stream:"
                   " conn %p stream %p nvec %ld fin %d"
                   " remaining %zu want-count %" PRIu64,
                   (long long)dc->iter,
                   (long long)sid,
                   (void *)cc->h3ssl.conn,
                   (void *)stream,
                   (long)nvec,
                   fin,
                   sc->write_want_remaining,
                   sc->write_want_count);
        }

        /* Re-check connection shutdown just before IO */
        if (SSL_get_shutdown(cc->h3ssl.conn) != 0) {
            Ns_Log(Ns_LogQuicDebug, "[%lld] H3 write: conn entered shutdown pre-write; stop", (long long)dc->iter);
            return NS_FALSE;
        }

        /* Respect per-stream write state */
        write_state = SSL_get_stream_write_state(stream);
        if (write_state != SSL_STREAM_STATE_OK) {
            H3DiscardState ds;

            Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] skip write: ws=%d kind=%s",
                   (long long)dc->iter, (long long)sid, write_state,
                   sc ? H3StreamKind_str(sc->kind) : "no-ctx");

            ds = h3_stream_skip_write_and_trim(cc, sc, h3_stream_id(sc), vecs, (int)nvec, fin, "stream state not OK");
            if (ds & (H3_DISCARD_ADVANCED | H3_DISCARD_FIN)) {
                did_progress = NS_TRUE;
                if (sc != NULL) {
                    sc->seen_io = NS_TRUE;
                }
            }

            /* Drive the stream object once to clear readiness */
            {
                int rv = SSL_handle_events(stream);
                Ns_Log(Ns_LogQuicDebug, "[%lld] SSL_handle_events in h3_conn_write_step stream %p => %d",
                       (long long)dc->iter, (void*)stream, rv);
            }

            /* If write-half is closed, don't keep W armed */
            PollsetDisableWrite(dc, stream, sc, "h3_conn_write_step SSL_STREAM_STATE not OK");
            goto after_sid;
        }

        /* Write each vec fully (or bail on WANT_*); add offset once per vec */
        for (int i = 0; i < (int)nvec; ++i) {
            size_t off = 0;

            while (off < vecs[i].len) {
                size_t    written = 0, remaining;
                uint64_t  flags   = 0;
                int       ok;

                if (Ns_LogSeverityEnabled(Ns_LogQuicDebug)
                    && sc->kind == H3_KIND_BIDI_REQ
                    && i == 0
                    && off < vecs[i].len) {
                    const uint8_t *bufPtr = vecs[i].base + off;
                    size_t         avail = vecs[i].len - off;
                    size_t         firstLen = quic_varint_len(bufPtr[0]);

                    /*
                     * The vector may end inside either varint. Check that
                     * the second varint starts inside the buffer before
                     * reading its first byte, then check its full length.
                     */
                    if (firstLen < avail) {
                        const uint8_t *second = bufPtr + firstLen;
                        size_t         secondLen = quic_varint_len(second[0]);

                        if (secondLen <= avail - firstLen) {
                            Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] write vector:"
                                   " varint 1: len %zu value %" PRIu64
                                   " varint 2: len %zu value %" PRIu64,
                                   (long long)dc->iter, (long long)sc->quic_sid,
                                   firstLen, quic_varint_decode(bufPtr, firstLen),
                                   secondLen, quic_varint_decode(second, secondLen));
                        }
                    }
                }

                if (Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
                    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] want to write %ld bytes on %s"
                           " blocking stream %d conn %d",
                           (long long)dc->iter, (long long)sid, vecs[i].len, H3StreamKind_str(sc->kind),
                           SSL_get_blocking_mode(stream), SSL_get_blocking_mode(cc->h3ssl.conn));
                }

                remaining = vecs[i].len - off;
                assert((SSL_get_mode(stream) & SSL_MODE_ENABLE_PARTIAL_WRITE) == 0);

                /*
                 * When nghttp3 marks this batch final, attach FIN to the last
                 * payload write. This allows OpenSSL to carry the final data
                 * and stream conclusion in the same QUIC STREAM frame.
                 */
                if (fin
                    && StreamCtxIsBidi(sc)
                    && i == (int)nvec - 1
                    && !H3_IO_HAS(sc, H3_IO_TX_FIN)) {
                    flags |= SSL_WRITE_FLAG_CONCLUDE;
                }

                ok = SSL_write_ex2(stream,
                                   vecs[i].base + off,
                                   remaining,
                                   flags,
                                   &written);

                Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] SSL_write_ex2 stream %p len %ld flags %04" PRIx64 ": ok %d written %ld",
                       (long long)dc->iter, (long long)sid, (void*)stream, vecs[i].len  - off, flags, ok, written);

                if (ok != 1) {
                    int err = SSL_get_error(stream, ok);

                    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                        sc->write_want_remaining = remaining;
                        sc->write_want_count++;

                        if (!sc->transport_blocked) {
                            nghttp3_conn_block_stream(cc->h3conn, sid);
                            sc->transport_blocked = NS_TRUE;
                        }

                        hit_want = NS_TRUE;
                        /*
                         * Keep the vector offset unchanged and wait for the pollset to
                         * report that the stream can make progress.
                         */
                        Ns_Log(Ns_LogQuicDebug,
                               "[%lld] H3[%lld] SSL_write_ex2 returned WANT; "
                               "remaining %zu, count %" PRIu64,
                               (long long)dc->iter,
                               (long long)sid,
                               remaining,
                               sc->write_want_count);
                        goto after_sid;
                    }

                    if (err == SSL_ERROR_SSL) {
                        unsigned long e = ERR_peek_error();
                        if (ERR_GET_LIB(e) == ERR_LIB_SSL) {
                            int r = ERR_GET_REASON(e);

                            if (r == SSL_R_STREAM_RESET) {
                                uint64_t appw = 0;

                                StreamCtxIoReset(sc);
                                (void)SSL_handle_events(stream);

                                if (SSL_get_stream_write_error_code(stream, &appw) == 1) {
                                    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] peer STOP_SENDING app=0x%llx",
                                           (long long)dc->iter, (long long)sid, (unsigned long long)appw);
                                } else {
                                    /* Some OpenSSL versions only expose it on the *read* side, or it isn't latched yet */
                                    uint64_t appr = 0;
                                    if (SSL_get_stream_read_error_code(stream, &appr) == 1) {
                                        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] peer app error (read side) app=0x%llx",
                                               (long long)dc->iter, (long long)sid, (unsigned long long)appr);
                                    } else {
                                        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] peer reset: no app code available yet",
                                               (long long)dc->iter, (long long)sid);
                                    }
                                }

                                /* Don't advance remaining offsets on this vec. */
                                nghttp3_conn_shutdown_stream_write(cc->h3conn, sid);
                                SharedMarkClosedByApp(&sc->sh);
                                ERR_clear_error();
                                (void)SSL_handle_events(stream);
                                Ns_Log(Ns_LogQuicDebug, "[%lld] SSL_handle_events in h3_conn_write_step ERR stream %p",
                                       (long long)dc->iter, (void*)stream);

                                PollsetDisableWrite(dc, stream, sc, "h3_conn_write_step SSL_R_STREAM_RESET");
                                goto next_sid;
                            }

                            if (r == SSL_R_STREAM_SEND_ONLY) {
                                /*
                                 * Treat this vector as discarded. The common code following
                                 * the write loop advances nghttp3 exactly once.
                                 */
                                Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] send-only restriction; skip vec",
                                       (long long)dc->iter, (long long)sid);
                                did_progress = NS_TRUE;
                                break; /* consume this vector below, then continue with the next */
                            }

                            if (r == SSL_R_PROTOCOL_IS_SHUTDOWN) {
                                /*
                                 * Connection-level teardown - propagate and stop writing.
                                 */
                                Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] protocol is shutdown; marking conn closing",
                                       (long long)dc->iter, (long long)sid);
                                h3_conn_mark_closing(cc);
                                ERR_clear_error();
                                return NS_FALSE;
                            }

                            if (r == SSL_R_STREAM_FINISHED) {
                                H3DiscardState ds;

                                write_state = SSL_get_stream_write_state(stream);

                                /*
                                 * OpenSSL may report STREAM_FINISHED while
                                 * SSL_get_stream_write_state() still reports
                                 * SSL_STREAM_STATE_OK. Treat the result as
                                 * terminal for further writes and discard the
                                 * current and remaining vectors so nghttp3
                                 * does not offer them again.
                                 */
                                Ns_Log(Warning,
                                       "[%lld] H3[%lld] write on finished "
                                       "stream; discarding pending output, "
                                       "write state %d",
                                       (long long)dc->iter,
                                       (long long)sid,
                                       write_state);

                                ds = h3_stream_skip_write_and_trim(cc, sc, h3_stream_id(sc),
                                                                   vecs + i, (int)nvec - i, fin,
                                                                   "stream finished");

                                if (ds & (H3_DISCARD_ADVANCED | H3_DISCARD_FIN)) {
                                    did_progress = NS_TRUE;
                                    sc->seen_io = NS_TRUE;
                                }

                                sc->wants_write = NS_FALSE;
                                ERR_clear_error();

                                PollsetDisableWrite(dc, stream, sc,
                                                    "h3_conn_write_step SSL_R_STREAM_FINISHED");

                                h3_conn_clear_wants_write_if_idle(cc);
                                goto next_sid;
                            }

                            Ns_Log(Error, "[%lld] H3[%lld] SSL_write_ex2: reason=%d (%s)",
                                   (long long)dc->iter, (long long)sid, r, ERR_reason_error_string(e));
                            /* Don't advance offsets for the partial vec; let nghttp3 retry/adjust. */
                            return NS_TRUE; /* be conservative: schedule another pass */
                        }
                    }

                    /* Non-SSL error path: log and stop; keep offsets unchanged for retry. */
                    ossl_log_error_detail(err, "h3_conn_write_step");
                    return NS_TRUE;
                }

                if (unlikely(written == 0u && remaining > 0u)) {
                    /*
                     * For a nonempty write, SSL_write_ex2() may report success only
                     * after accepting application data. A successful zero-length result
                     * therefore violates the OpenSSL API contract. Retrying on W could
                     * produce an immediate no-progress loop, so terminate the affected
                     * connection.
                     */
                    Ns_Log(Error,
                           "[%lld] H3[%lld] SSL_write_ex2 succeeded without progress: "
                           "remaining %zu; closing connection",
                           (long long)dc->iter,
                           (long long)sid,
                           remaining);

                    quic_conn_enter_shutdown(cc, "SSL_write_ex2 succeeded without progress", 0u);
                    return NS_FALSE;
                }

                /*
                 * Chunk written successfully.
                 */
                //NsHexPrint("write buffer", vecs[i].base, vecs[i].len, 32, NS_FALSE);

                if (written != remaining) {
                    Ns_Log(Warning,
                           "[%lld] H3[%lld] SSL_write_ex2 returned unexpected progress "
                           "%zu of %zu bytes",
                           (long long)dc->iter, (long long)sid,
                           written, remaining);

                    goto after_sid;
                }
                if ((flags & SSL_WRITE_FLAG_CONCLUDE) != 0u) {
                    fin_concluded_by_write = NS_TRUE;
                }
                if (written > 0u) {
                    sc->write_want_remaining = 0u;
                    QuicNoteProgress(dc);
                }

                off           += written;
                did_progress   = NS_TRUE;
                sc->seen_io    = NS_TRUE;
            }

            /*
             * The vector was written or deliberately discarded. Tell nghttp3
             * that it has been consumed.
             */
            h3_stream_advance_and_trim(sc, sid, vecs[i].base, vecs[i].len,
                                       (fin_concluded_by_write && i == (int)nvec - 1));
        }

        /*
         * Complete FIN processing after all vectors. Prefer attaching FIN to the
         * final payload write; retain SSL_stream_conclude() as the fallback when
         * no successful payload write concluded the stream.
         */
        if (fin
            && StreamCtxIsBidi(sc)
            && !H3_IO_HAS(sc, H3_IO_TX_FIN)) {

            if (fin_concluded_by_write) {
                H3_IO_SET(sc, H3_IO_TX_FIN);
                did_progress  = NS_TRUE;

                Ns_Log(Ns_LogQuicDebug,
                       "[%lld] H3 write_step final write concluded stream",
                       (long long)dc->iter);
            } else {
                /*
                 * No payload write concluded the stream. Zero-length FIN is
                 * normally handled by the nvec == 0 path above; retain this
                 * explicit conclusion as a defensive fallback.
                 */
                if (SSL_get_stream_write_state(stream) == SSL_STREAM_STATE_OK) {
                    int ok = SSL_stream_conclude(stream, 0);

                    if (ok == 1) {
                        H3_IO_SET(sc, H3_IO_TX_FIN);
                        did_progress  = NS_TRUE;

                        Ns_Log(Ns_LogQuicDebug,
                               "[%lld] H3 write_step explicitly concluded stream",
                               (long long)dc->iter);

                    } else {
                        const int err = SSL_get_error(stream, ok);

                        if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {

                            /*
                             * Do not set TX_FIN yet. Keep write processing armed
                             * so that conclusion can be retried later.
                             */
                            Ns_Log(Ns_LogQuicDebug,
                                   "[%lld] H3 write_step conclude WANT "
                                   "sets sc->wants_write",
                                   (long long)dc->iter);
                            hit_want        = NS_TRUE;
                            sc->wants_write = NS_TRUE;

                        } else {
                            /*
                             * The transport cannot accept the FIN. Prevent nghttp3
                             * from scheduling this stream again.
                             */
                            ERR_clear_error();
                            nghttp3_conn_shutdown_stream_write(
                                                               cc->h3conn, h3_stream_id(sc));
                            StreamCtxIoReset(sc);

                            PollsetDisableWrite(
                                                dc, stream, sc,
                                                "h3_conn_write_step hard failure on conclude");
                        }
                    }
                }
            }
        }

        /* Finalize once per SID, after the conclude attempt. */
        if (!StreamCtxIsServerUni(sc)) {
            (void)h3_stream_maybe_finalize(sc, "h3_conn_write_step");
        }

    after_sid:
        /*
         * Several paths reaching this label can finalize or detach the stream.
         * A detached stream remains allocated until PollsetSweep(), but its
         * pollset slot must no longer be inspected or updated.
         */
        if (sc == NULL
            || stream == NULL
            || sc->ssl != stream
            || sc->pidx == (size_t)-1
            || sc->pidx >= PollsetCount(dc)
            || h3->ssl_items.data[sc->pidx] != stream) {

            goto next_sid;
        }

        /*
         * Defer QUIC reactor processing until all writable SIDs have been
         * serviced. The connection-level call below flushes the accumulated
         * stream work, allowing frames to be coalesced and avoiding redundant
         * UDP socket probes.
         */
        {
            const SharedTxStatus status = SharedTxStatusRead(&sc->sh);

            /*
             * The data-reader callback serves a stream at most once in one
             * h3_conn_write_step() call. The producer may have filled
             * tx_queued while this pass drained tx_pending. Schedule
             * another local pass for either queue; this does not depend
             * on OpenSSL write readiness.
             */
            if (!hit_want
                && !sc->transport_blocked
                && StreamCtxIsBidi(sc)
                && !H3_IO_HAS(sc, H3_IO_TX_FIN | H3_IO_RESET)
                && SharedTxStatusHasData(&status)) {

                SharedRequestResume(&cc->shared, &sc->sh,
                                    h3_stream_id(sc));
                need_local_retry = NS_TRUE;

                Ns_Log(Ns_LogQuicDebug,
                       "[%lld] H3[%lld] scheduling local retry, "
                       "queued %d pending %zu",
                       (long long)dc->iter,
                       (long long)sc->quic_sid,
                       status.queued,
                       status.pending_bytes);
            }
        }

        //Ns_Log(Ns_LogQuicDebug, "[%lld] SSL_handle_events in h3_conn_write_step after_sid stream %p => %d",
        //       (long long)dc->iter, (void*)stream, SSL_handle_events(stream));

        /* Per-stream W decision:
         * - keep W if we hit WANT_* on this stream,
         * - or if app still has tx pending for this stream.
         */
        if (StreamCtxIsServerUni(sc)) {
            /* leave policy as-is for CTRL/QPACK */
        } else if (sc->transport_blocked) {
            PollsetEnableWrite(dc, stream, sc, "after_sid, transport blocked");
        } else {
            PollsetDisableWrite(dc, stream, sc, "h3_conn_write_step transport writable");
        }

        /*
         * nghttp3 retains the unconsumed vector. Continuing this write step
         * would immediately offer the same blocked stream again.
         */

        if (hit_want) {
            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] H3[%lld] ending write pass after WANT:"
                   " progress %d local-retry %d",
                   (long long)dc->iter,
                   (long long)sid,
                   (int)did_progress,
                   (int)need_local_retry);

            /*
             * Yield to driver event processing rather than immediately
             * selecting the same unconsumed vector again.
             */
            break;
        }

    next_sid:
        /* Continue outer loop to pull next sid/vecs from nghttp3 */
        ;
    }

    /*
     * Drive the CONNECTION once if anything happened (bytes written, FIN).
     * This flushes coalesced frames across streams into datagrams.
     */
    if (did_progress) {
        (void)SSL_handle_events(cc->h3ssl.conn);
        Ns_Log(Ns_LogQuicDebug,
               "[%lld] SSL_handle_events in h3_conn_write_step final conn %p",
               (long long)dc->iter, (void *)cc->h3ssl.conn);
    }

    /*
     * Request another local drain pass only when body data remains after
     * the per-stream service limit. Stream readiness, including WANT_*,
     * is handled by pollset events.
     */
    return need_local_retry;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_conn_has_pending_work --
 *
 *      Determine whether an HTTP/3 connection has pending stream or
 *      resume work that requires further writer activity.
 *
 *      The check covers queued resume notifications and per-stream work,
 *      including write requests, response headers ready for submission,
 *      and queued body data.
 *
 *      The connection-level cc->wants_write flag is intentionally not
 *      considered. This predicate is used by
 *      h3_conn_clear_wants_write_if_idle() to decide whether that flag can
 *      be cleared; including it would make a set flag self-sustaining.
 *
 * Results:
 *      Returns NS_TRUE when pending writer work exists; otherwise
 *      NS_FALSE.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static bool
h3_conn_has_pending_work(ConnCtx *cc)
{
    Tcl_HashSearch  it;
    Tcl_HashEntry  *he;

    /*
     * Do not inspect cc->wants_write here. This function is used to
     * determine whether that scheduling flag can be cleared.
     */

    if (SharedHasResumePending(&cc->shared)) {
        return NS_TRUE;
    }

    for (he = Tcl_FirstHashEntry(&cc->streams, &it);
         he != NULL;
         he = Tcl_NextHashEntry(&it)) {
        StreamCtx *sc = Tcl_GetHashValue(he);

        if (sc == NULL) {
            continue;
        } else {

            if (sc->wants_write) {
                return NS_TRUE;
            }
            NS_TA_ASSERT_HELD(cc, affinity);

            if (StreamCtxIsBidi(sc)
                && SharedHdrsIsReady(&sc->sh)
                && Ns_AtomicUint32LoadRelaxed(&sc->hdrs_submitted) == 0u) {
                return NS_TRUE;

            } else {
                SharedTxStatus status = SharedTxStatusRead(&sc->sh);

                if (SharedTxStatusHasData(&status)) {
                    return NS_TRUE;
                }
            }

            /*
             * Preserve the remaining existing stream-work checks here.
             */
        }
    }

    return NS_FALSE;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_conn_has_active_producer --
 *
 *      Determine whether a request belonging to this HTTP/3 connection
 *      has been dispatched to a connection thread but its response has
 *      not yet reached a terminal state.
 *
 *      While such a stream exists, a connection or writer thread may
 *      publish response data asynchronously. With SO_REUSEPORT, the
 *      resulting wake datagram is not guaranteed to reach the QUIC
 *      driver thread owning this connection, so that thread must use a
 *      bounded poll timeout.
 *
 * Results:
 *      NS_TRUE when at least one dispatched request may still publish
 *      response work; otherwise NS_FALSE.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static bool
h3_conn_has_active_producer(ConnCtx *cc)
{
    Tcl_HashSearch  search;
    Tcl_HashEntry  *hPtr;

    for (hPtr = Tcl_FirstHashEntry(&cc->streams, &search);
         hPtr != NULL;
         hPtr = Tcl_NextHashEntry(&search)) {
        const StreamCtx *sc = Tcl_GetHashValue(hPtr);
        uint32_t         io_state;

        if (sc == NULL || !StreamCtxIsBidi(sc)) {
            continue;
        }

        io_state = H3_IO_STATE(sc);

        if ((io_state & H3_IO_REQ_DISPATCHED) != 0u
            && (io_state & (H3_IO_TX_FIN | H3_IO_RESET)) == 0u) {
            return NS_TRUE;
        }
    }

    return NS_FALSE;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_conn_clear_wants_write_if_idle --
 *
 *      Clear the connection-level write scheduling flag when no pending
 *      stream or resume work remains.
 *
 *      The pending-work check intentionally excludes cc->wants_write
 *      itself, since this function determines whether that flag can be
 *      cleared. Pending response headers, queued body data, per-stream
 *      write requests, or resume notifications keep the flag armed.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      When the connection has no pending work, clears cc->wants_write
 *      and updates the connection's poll interest.
 *
 *----------------------------------------------------------------------
 */
static void
h3_conn_clear_wants_write_if_idle(ConnCtx *cc)
{
    bool pending_work;

    NS_TA_ASSERT_HELD(cc, affinity);

    pending_work = h3_conn_has_pending_work(cc);

    if (!pending_work) {
        cc->wants_write = NS_FALSE;
        PollsetUpdateConnPollInterest(cc);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * h3_conn_mark_wants_write --
 *
 *      Mark the HTTP/3 connection as needing a write pass, and ensure
 *      that the specified stream is also POLLOUT-enabled. This helper
 *      is typically called when new data, headers, or FIN frames become
 *      ready to send, or when a previous SSL_write_ex2() returned a
 *      WANT_* condition that requires rescheduling.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      - Sets cc->wants_write = NS_TRUE, ensuring the writer thread will
 *        perform another h3_conn_write_step().
 *      - Calls PollsetEnableWrite() on the given stream if it still has
 *        an active SSL object, so it will be serviced on the next pass.
 *
 *----------------------------------------------------------------------
 */
static inline void
h3_conn_mark_wants_write(ConnCtx *cc, StreamCtx *sc, const char *why)
{
    NS_TA_ASSERT_HELD(cc, affinity);

    cc->wants_write = NS_TRUE;  /* drives another h3_conn_write_step pass */

    /* Also re-arm W on the specific stream if we still have it */
    if (sc->ssl) {
        PollsetEnableWrite(cc->dc, sc->ssl, sc, why ? why : "wants_write");
    }
}

/*
 *----------------------------------------------------------------------
 *
 * h3_conn_mark_closing --
 *
 *      Place an HTTP/3 connection in terminal application-level
 *      shutdown. When the connection is still active, change its state
 *      to closing. Permanently stop its shared resume queue and clear
 *      connection-level write scheduling.
 *
 *      The function is idempotent and may be called repeatedly while
 *      shutdown is in progress. The caller must hold the connection's
 *      thread affinity.
 *
 * Results:
 *
 *      None.
 *
 * Side effects:
 *
 *      May change connection_state from active to closing. Calls
 *      SharedResumeStop(), which discards queued resume requests and
 *      prevents producers from scheduling new ones. Clears wants_write
 *      and expecting_send.
 *
 *      This function does not call SSL_shutdown(), modify pollset
 *      membership, or release connection or stream resources. Those
 *      operations remain the responsibility of the normal connection
 *      shutdown path.
 *
 *----------------------------------------------------------------------
 */
static void
h3_conn_mark_closing(ConnCtx *cc)
{
    NS_TA_ASSERT_HELD(cc, affinity);

    if (cc->connection_state == 0) {
        cc->connection_state = 1;
    }
    SharedResumeStop(&cc->shared);

    cc->wants_write = NS_FALSE;
    cc->expecting_send = NS_FALSE;
}
/*
 *----------------------------------------------------------------------
 *
 * h3_conn_maybe_raise_client_bidi_credit --
 *
 *      Adjust the QUIC/HTTP3 connection's advertised limit for the
 *      number of concurrent client-initiated bidirectional streams if
 *      needed. Each incoming stream ID encodes its ordinal number as
 *      (sid >> 2), and the server must increase its "max streams bidi"
 *      credit when it observes a higher ordinal than previously allowed.
 *
 *      This helper computes the desired cumulative credit (ordinal + 1)
 *      and updates both the nghttp3 connection state and the cached
 *      cc->client_max_bidi_streams value.
 *
 * Arguments:
 *      cc   - Connection context.
 *      sid  - QUIC stream ID of a newly seen client-initiated BIDI stream.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      - Calls nghttp3_conn_set_max_client_streams_bidi() when credit
 *        must be raised.
 *      - Updates cc->client_max_bidi_streams.
 *
 *----------------------------------------------------------------------
 */
static inline void
h3_conn_maybe_raise_client_bidi_credit(ConnCtx *cc, uint64_t sid)
{
    /* client-initiated bidi ordinals: 0,1,2,…  => sid >> 2 */
    uint64_t ord1 = (sid >> 2) + 1;       /* desired cumulative credit */

    if (ord1 > cc->client_max_bidi_streams) {
        nghttp3_conn_set_max_client_streams_bidi(cc->h3conn, ord1);
        cc->client_max_bidi_streams = ord1;
        Ns_Log(Ns_LogQuicDebug, "h3 bidi credit -> %llu", (unsigned long long)ord1);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * h3_conn_unblock_settings_waiters --
 *
 *      Re-enable read processing for client-initiated bidirectional
 *      request streams that became readable before the peer's HTTP/3
 *      SETTINGS frame was processed.
 *
 *      Such streams are parked by h3_stream_drain(): their read interest
 *      is disabled and waiting_for_settings is set, leaving the request
 *      bytes buffered in OpenSSL. Once on_recv_settings() has recorded
 *      the SETTINGS frame, this function scans the connection's stream
 *      registry and rearms every stream parked for this reason.
 *
 *      This function is called from post-event processing rather than
 *      directly from on_recv_settings(), avoiding recursive stream
 *      processing from within an nghttp3 callback.
 *
 * Results:
 *      NS_TRUE when at least one request stream was rearmed; otherwise
 *      NS_FALSE.
 *
 * Side effects:
 *      Consumes the connection's settings-unblock notification, clears
 *      waiting_for_settings on affected streams, and adds read interest
 *      for their OpenSSL stream objects. It does not itself consume any
 *      request-stream data.
 *
 *----------------------------------------------------------------------
 */
static bool
h3_conn_unblock_settings_waiters(ConnCtx *cc)
{
    Tcl_HashSearch  search;
    Tcl_HashEntry  *entry;
    NsTLSConfig    *dc = cc->dc;
    bool            unblocked = NS_FALSE;

    if (!cc->settings_unblock_pending || !cc->settings_seen) {
        return NS_FALSE;
    }

    cc->settings_unblock_pending = NS_FALSE;

    for (entry = Tcl_FirstHashEntry(&cc->streams, &search);
         entry != NULL;
         entry = Tcl_NextHashEntry(&search)) {
        StreamCtx *sc = Tcl_GetHashValue(entry);

        if (sc == NULL
            || !sc->waiting_for_settings
            || sc->ssl == NULL
            || sc->pidx == (size_t)-1
            || sc->pidx >= PollsetCount(dc)
            || dc->u.h3.ssl_items.data[sc->pidx] != sc->ssl) {
            continue;
        }

        sc->waiting_for_settings = NS_FALSE;
        PollsetEnableRead(dc, sc->ssl, sc);
        unblocked = NS_TRUE;
    }

    return unblocked;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_conn_dispatch_ready_requests --
 *
 *      Retry dispatching completed HTTP/3 requests that could not
 *      previously be admitted to a connection pool. Such requests remain
 *      marked with H3_IO_REQ_READY and retain their socket ownership after
 *      NsDispatchRequest() returns NS_TIMEOUT.
 *
 *      The connection's stream registry is scanned rather than the SSL
 *      pollset because a request stream may no longer have read interest
 *      after receiving FIN, while still awaiting connection-pool capacity.
 *
 * Results:
 *      NS_TRUE if at least one request remains deferred after returning
 *      NS_TIMEOUT; otherwise NS_FALSE. The caller uses this result to
 *      schedule another pass after the configured drain timeout.
 *
 * Side effects:
 *      Calls SockDispatchFinishedRequest() for eligible bidirectional
 *      request streams. On successful dispatch, clears H3_IO_REQ_READY
 *      and transfers socket ownership to the connection queue. Requests
 *      that remain deferred retain their socket and dispatch-ready state.
 *
 *----------------------------------------------------------------------
 */
static bool
h3_conn_dispatch_ready_requests(ConnCtx *cc)
{
    Tcl_HashSearch search;
    Tcl_HashEntry *hPtr;
    bool           deferred = NS_FALSE;

    for (hPtr = Tcl_FirstHashEntry(&cc->streams, &search);
         hPtr != NULL;
         hPtr = Tcl_NextHashEntry(&search)) {
        StreamCtx *sc = Tcl_GetHashValue(hPtr);

        if (sc->kind == H3_KIND_BIDI_REQ
            && H3_IO_HAS(sc, H3_IO_REQ_READY)
            && !H3_IO_HAS(sc, H3_IO_REQ_DISPATCHED)
            && sc->nsSock != NULL) {
            Ns_ReturnCode result = SockDispatchFinishedRequest(sc);

            if (result == NS_OK) {
                H3_IO_CLEAR(sc, H3_IO_REQ_READY);
            } else if (result == NS_TIMEOUT) {
                deferred = NS_TRUE;
            }
        }
    }

    return deferred;
}


/*======================================================================
 * Function Implementations: HTTP/3 Header Processing
 *======================================================================
 */

/*
 *----------------------------------------------------------------------
 *
 * h3_stream_build_resp_headers --
 *
 *      Build the HTTP/3 response header block for the stream associated
 *      with sock. statusCode is encoded as the :status pseudo-header.
 *      The supplied header set is expected to contain the merged,
 *      sanitized response headers.
 *
 *      httpVersion is ignored because HTTP/3 does not encode an HTTP
 *      version in the response header block. out_obj is likewise unused;
 *      the encoded nghttp3 name/value array is stored in the stream
 *      context for transmission by the QUIC driver.
 *
 * Results:
 *      NS_TRUE when the header block was built successfully; otherwise
 *      NS_FALSE.
 *
 * Side effects:
 *      Replaces the pending response headers in the stream context and
 *      updates response-body and content-length state. When out_len is
 *      non-NULL, stores the number of encoded name/value fields there.
 *
 *----------------------------------------------------------------------
 */
static bool
h3_stream_build_resp_headers(Ns_Sock *sock,
                             double UNUSED(httpVersion),
                             int statusCode,
                             const Ns_Set *merged,
                             void *UNUSED(out_obj),
                             size_t *out_len)
{
    NsTLSConfig *dc;
    StreamCtx   *sc;
    size_t       nvlen = 0, nvcap = 0;
    nghttp3_nv  *nva = NULL;
    Tcl_DString *store;
    bool         success = NS_TRUE; /* we want to push an empty iovec in successful cases */

    dc = sock->driver->arg;
    sc = StreamCtxFromSock(dc, sock);
    if (sc == NULL) {
        goto fail;
    }

    store = &sc->resp_nv_store;

    /* Start fresh for this response */
    Tcl_DStringSetLength(store, 0);
    if (sc->resp_nv) {
        ns_free(sc->resp_nv);
        sc->resp_nv = NULL;
    }
    sc->resp_nvlen = 0;

    /* 1) :status  -  map 101 -> 200 for HTTP/3 */
    {
        char s3[3];

        if (statusCode == 101) {
            Ns_Log(Ns_LogQuicDebug, "h3: status code 101 not allowed in HTTP/3; remapping to 200");
            statusCode = 200;
        }
        s3[0] = (char)('0' + (statusCode / 100) % 10);
        s3[1] = (char)('0' + (statusCode / 10)  % 10);
        s3[2] = (char)('0' + (statusCode % 10));
        if (h3_headers_nv_append(store, &nva, &nvlen, &nvcap, ":status", 7, s3, 3) != 0) {
            goto fail;
        }
    }

    /* 2) Regular headers from merged set.
     *    Keys are guaranteed lowercase already.
     *    Filter hop-by-hop headers which are illegal/meaningless in H3.
     */
    for (size_t i = 0; i < Ns_SetSize(merged); ++i) {
        size_t klen, vlen;
        const char *key = Ns_SetKey(merged, i);
        const char *val = Ns_SetValue(merged, i);

        if (key == NULL || val == NULL) {
            continue;
        }

        klen = strlen(key);
        vlen = strlen(val);

        /* Drop hop-by-hop */
        if (h3_headers_is_invalid_response_field(key, klen, val, vlen)) {
            continue;
        }

        if (h3_headers_nv_append(store, &nva, &nvlen, &nvcap,
                                 key, klen,
                                 val, vlen) != 0) {
            Ns_Log(Error, "h3: could not push response header to nghttp3");
            goto fail;
        }
    }

    /* 3) Finalize pointers into the contiguous store.
     *    IMPORTANT: do not append to store after this point.
     */
    {
        const uint8_t *ptr = (const uint8_t *)store->string;
        for (size_t i = 0; i < nvlen; ++i) {
            nva[i].name  = (const uint8_t *)ptr;
            ptr += nva[i].namelen;
            nva[i].value = (const uint8_t *)ptr;
            ptr += nva[i].valuelen;
        }
    }

    /* Publish to StreamCtx */
    sc->resp_nv    = nva;
    sc->resp_nvlen = nvlen;

    h3_headers_log_nv(sc, sc->resp_nv,  sc->resp_nvlen, "h3_stream_build_resp_headers");

    sc->response_allow_body = h3_response_allows_body(statusCode, sc->method);
    {
        const char *contentLength = Ns_SetGetValue(merged, "content-length", NULL);

        sc->response_has_non_zero_content_length = contentLength != NULL
            ? strtol(contentLength, NULL, 10) > 0
            : NS_FALSE;
    }

 done:
    if (out_len != NULL) {
        *out_len = nvlen;
    }

    /* No CRLF bytes produced  -  let the writer submit nv to nghttp3. */
    return success;

 fail:
    if (nva != NULL) {
        ns_free(nva);
    }
    nvlen = 0;
    success = NS_FALSE;
    goto done;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_headers_is_invalid_response_field --
 *
 *      Determine whether a given HTTP header field is invalid or
 *      prohibited in an HTTP/3 *response*. This routine is used to
 *      filter out headers that violate HTTP/3 or RFC 9114 rules before
 *      encoding or forwarding a response header block.
 *
 *      Specifically, the following are considered invalid:
 *        - Pseudo-header fields (names beginning with ':').
 *        - Empty field names.
 *        - HTTP/1.x hop-by-hop headers such as "Connection",
 *          "Keep-Alive", "Proxy-Connection", "Upgrade",
 *          and "transfer-encoding".
 *        - The "TE" header, which is only valid in requests.
 *
 * Results:
 *      Returns NS_TRUE if the header must be excluded from an HTTP/3
 *      response, NS_FALSE otherwise.
 *
 * Side effects:
 *      None. This is a pure predicate used for response header filtering.
 *
 *----------------------------------------------------------------------
 */
static bool
h3_headers_is_invalid_response_field(const char *name, size_t nlen,
                                     const char *val,  size_t vlen)
{
    /* Defensive: never forward pseudo or empty */
    if (nlen == 0 || name[0] == ':') {
        return NS_TRUE;
    }

    /* HTTP/1.1 hop-by-hop headers are forbidden in H2/H3 */
    if ((nlen == 10 && memcmp(name, "connection",         10) == 0) ||
        (nlen == 10 && memcmp(name, "keep-alive",         10) == 0) ||
        (nlen == 17 && memcmp(name, "proxy-connection",   17) == 0) ||
        (nlen == 7  && memcmp(name, "upgrade",            7)  == 0) ||
        (nlen == 17 && memcmp(name, "transfer-encoding",  17) == 0)) {
        return NS_TRUE;
    }

    /*
     * The "TE" (transfer-encoding) header field is only meaningful/allowed
     * for requests and not for responses; just drop it.
     */
    if (nlen == 2 && name[0] == 't' && name[1] == 'e') {
        (void)val; (void)vlen;
        return NS_TRUE;
    }

    return NS_FALSE;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_headers_field_section_size --
 *
 *      Compute the total encoded size of an HTTP/3 (QPACK) header field
 *      section according to RFC 9114 §4.1.1, which defines the field
 *      section size as the sum of each field's name length, value length,
 *      and an additional 32 bytes of overhead per field.
 *
 * Results:
 *      Returns the computed total field section size in bytes.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

static size_t
h3_headers_field_section_size(const nghttp3_nv *nva, size_t nvlen)
{
    size_t n = 0;
    for (size_t i = 0; i < nvlen; ++i) {
        n += nva[i].namelen + nva[i].valuelen + 32; /* per RFC semantics */
    }
    return n;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_headers_nv_append --
 *
 *      Append a single HTTP/3 (nghttp3) name/value header pair to a
 *      growing dynamic array of nghttp3_nv structures and to a backing
 *      Tcl_DString buffer that holds the serialized header bytes.
 *
 *      This function handles both capacity growth and safe accumulation:
 *        - If the nv array is full, it reallocates it with doubled capacity.
 *        - The header name and value bytes are appended back-to-back to
 *          the Tcl_DString; only lengths are stored in nghttp3_nv.
 *        - No pointers into Tcl_DString are stored during construction,
 *          since its memory may move as it grows.
 *        - The caller can later fix up the final base pointers once
 *          the DString's address becomes stable.
 *
 * Results:
 *      Returns 0 on success, or NGHTTP3_ERR_NOMEM if allocation fails.
 *
 * Side effects:
 *      - May reallocate *pnva.
 *      - Extends the Tcl_DString with header name/value bytes.
 *      - Updates *pnvlen and *pnvcap.
 *
 *----------------------------------------------------------------------
 */
static int
h3_headers_nv_append(Tcl_DString *store, nghttp3_nv **pnva, size_t *pnvlen, size_t *pnvcap,
                     const char *name, size_t nlen, const char *val, size_t vlen)
{
    nghttp3_nv *nva = *pnva;
    size_t      nvlen = *pnvlen, nvcap = *pnvcap;

    if (nvlen == nvcap) {
        size_t newcap = (nvcap == 0 ? 8 : nvcap * 2);
        nghttp3_nv *nv2 = (nghttp3_nv *)ns_realloc(nva == NULL ? NULL : nva, newcap * sizeof(*nva));

        //Ns_Log(Ns_LogQuicDebug, "h3_headers_nv_append performs REALLOC");
        if (nv2 == NULL) {
            return NGHTTP3_ERR_NOMEM;
        }
        /* if previously on stack, caller passed pnva pointing to heap already;
           here we always use heap to keep C99 simple. */
        *pnva   = nva = nv2;
        *pnvcap = nvcap = newcap;
    }

    /*
     * Append name and value to the backing string buffer.
     *
     * We intentionally do NOT take pointers here. Tcl_DString may reallocate as it
     * grows, which would invalidate any pointers captured during construction.
     *
     * Instead we record only lengths (namelen/valuelen). Because we append each
     * header as two back-to-back segments  -  [name][value], with no separators  -  the
     * bytes in the DString are densely packed and in a deterministic order. We'll
     * compute the final pointers in a single sweep after the last append, when the
     * buffer address is stable.
     *
     * NOTE: This relies on the invariant that for every header we append `name`
     * immediately followed by `value`, and that no other bytes are inserted between
     * headers during construction.
     */

    Tcl_DStringAppend(store, name, (TCL_SIZE_T)nlen);
    Tcl_DStringAppend(store, val,  (TCL_SIZE_T)vlen);

    nva[nvlen].namelen  = nlen;
    nva[nvlen].valuelen = vlen;
    nva[nvlen].flags    = NGHTTP3_NV_FLAG_NONE;

    *pnvlen = nvlen + 1;

    return 0;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_headers_log_nv --
 *
 *      Produce a human-readable log of a set of HTTP/3 (nghttp3) header
 *      name/value pairs for diagnostic or debugging purposes.
 *
 *      The function formats all headers in "name: value" form, separated
 *      by newlines, into a temporary Tcl_DString, then emits a single
 *      Ns_Log(Notice) message including:
 *        - the stream ID and connection iteration counter,
 *        - a descriptive label (e.g., "request", "response"),
 *        - the number of fields,
 *        - the estimated total field section size (RFC 9114 semantics),
 *        - the peer's advertised maximum field section size, and
 *        - the formatted headers themselves.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Logs a formatted header dump at Notice level; allocates a temporary
 *      Tcl_DString which is freed before returning.
 *
 *----------------------------------------------------------------------
 */
static void
h3_headers_log_nv(const StreamCtx *sc, const nghttp3_nv *nva, size_t nvlen, const char* label)
{
    Tcl_DString ds;

    if (!Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
        return;
    }

    Tcl_DStringInit(&ds);
    for (size_t i = 0; i < nvlen; i++) {
        Tcl_DStringAppend(&ds,  (const char*)nva[i].name, (TCL_SIZE_T)nva[i].namelen);
        Tcl_DStringAppend(&ds, ": ", 2);
        Tcl_DStringAppend(&ds, (const char*)nva[i].value,  (TCL_SIZE_T)nva[i].valuelen);
        Tcl_DStringAppend(&ds, "\n", 1);
    }

    /*Ns_Log(Ns_LogQuicDebug, "H3[%lld] nva section_size=%zu (peer_max_field_section_size=%llu, nv=%zu) header storage %d bytes in %p",
      (long long)sc->h3_sid, h3_headers_field_section_size(nva, nvlen),
      cc->peer_max_field_section_size, nvlen,
      sc->resp_nv_store.length, (void*)sc);*/

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] NVA %s (%ld header fields, estimated size %ld, peer_max_size %" PRIu64 ")\n%s",
           (long long)sc->cc->dc->iter, (long long)sc->quic_sid, label, nvlen,
           h3_headers_field_section_size(nva, nvlen),
           sc->cc->client_max_field_section_size,
           ds.string);

    Tcl_DStringFree(&ds);
}


/* H3 data flow */
/*
 *----------------------------------------------------------------------
 *
 * h3_stream_read_h3 --
 *
 *      Feed bytes or FIN to nghttp3. Older versions request a reset via
 *      a callback; honor it after a successful read, outside the callback.
 *      Newer versions return a connection error for malformed messages.
 *
 * Results:
 *      The nghttp3 read result, or a negative result if this request
 *      stream was reset with H3_MESSAGE_ERROR.
 *
 * Side effects:
 *      Resets the request stream on a callback, or shuts down the QUIC
 *      connection on a returned malformed-message error.
 *
 *----------------------------------------------------------------------
 */
static nghttp3_ssize
h3_stream_read_h3(StreamCtx *sc, const uint8_t *bytes, size_t length, int fin)
{
    ConnCtx      *cc = sc->cc;
    int64_t       sid = (int64_t)sc->quic_sid;
    nghttp3_ssize nread = nghttp3_conn_read_stream(cc->h3conn, sid,
                                                  bytes, length, fin);

    if (nread == NGHTTP3_ERR_MALFORMED_HTTP_HEADER
        || nread == NGHTTP3_ERR_MALFORMED_HTTP_MESSAGING) {
        /*
         * Since nghttp3 1.11, a malformed message is a connection
         * error. Once the read returns it, nghttp3 only permits
         * deleting the connection. Detach all streams now so neither
         * reads nor writes can use its HTTP/3 state before cleanup.
         */
        quic_conn_enter_shutdown(cc, "malformed HTTP/3 message", NGHTTP3_H3_MESSAGE_ERROR);

    } else if (nread >= 0 && sc->message_error_pending) {
        const uint64_t errorCode = NGHTTP3_H3_MESSAGE_ERROR;

        sc->message_error_pending = NS_FALSE;
        /*
         * SSL_stream_reset() sets the response-side error code. OpenSSL
         * cancels any unfinished receive side when SSL_free() reaps the
         * stream; it has no public STOP_SENDING API that takes a code.
         */
        h3_stream_abort_response(sc, errorCode, "malformed HTTP/3 message");
        (void)nghttp3_conn_shutdown_stream_read(cc->h3conn, sid);
        (void)nghttp3_conn_close_stream(cc->h3conn, sid, errorCode);
        cc->wants_write = NS_TRUE;
        nread = NGHTTP3_ERR_MALFORMED_HTTP_MESSAGING;
    }

    return nread;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_stream_feed_pending --
 *
 *      Feed any buffered receive data for a given HTTP/3 stream into the
 *      nghttp3 connection for decoding and header/body processing.
 *
 *      The function reads from the stream's local receive buffer
 *      (sc->rx_hold, sc->rx_off … sc->rx_len) and calls
 *      nghttp3_conn_read_stream() repeatedly until all pending data is
 *      consumed or the peer flow control blocks further reading.
 *
 *      For client-initiated unidirectional (UNI) streams that are marked
 *      as ignorable, the function simply discards unread data without
 *      passing it to nghttp3.
 *
 *      When the stream's receive buffer becomes empty and a deferred FIN
 *      (end of stream) flag is pending, a final zero-length read is issued
 *      with fin=1 to deliver the end-of-stream signal to nghttp3.
 *
 * Results:
 *      Returns an H3FeedResultCode:
 *          FEED_OK_PROGRESS - data consumed normally
 *          FEED_OK_BLOCKED  - nghttp3 temporarily blocked, retry later
 *          FEED_EOF         - stream FIN delivered
 *          FEED_ERR         - nghttp3 reported an error
 *
 * Side effects:
 *      - Advances sc->rx_off as data is consumed.
 *      - May clear sc->rx_fin_pending and set sc->eof_seen.
 *      - Calls nghttp3_conn_read_stream() one or more times.
 *      - Produces verbose diagnostic logs.
 *
 *----------------------------------------------------------------------
 */
static H3FeedResultCode
h3_stream_feed_pending(StreamCtx *sc, uint64_t sid)
{
    /* Drain-and-ignore payload for UNI streams we don't hand to nghttp3. */
    if (StreamCtxIsClientUni(sc) && sc->ignore_uni && sc->rx_off < sc->rx_len) {
        sc->rx_off = sc->rx_len;
        return FEED_OK_PROGRESS;
    }

    while (sc->rx_off < sc->rx_len) {
        const uint8_t *p = sc->rx_hold + sc->rx_off;
        size_t         n = sc->rx_len  - sc->rx_off, adv;
        ssize_t        rv;

        sc->rx_emitted_in_pass = 0;   // reset before each call of nghttp3_conn_read_stream

        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%llu] h3_stream_feed_pending into nghttp3_conn_read_stream buffer %p len %ld (no fin)",
               (long long)sc->cc->dc->iter, (unsigned long long)sid, (const void*)p, n);
        rv = h3_stream_read_h3(sc, p, n, 0);
        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%llu] h3_stream_feed_pending into nghttp3_conn_read_stream buffer %p len %ld (no fin) -> consumed %ld recv %ld",
               (long long)sc->cc->dc->iter, (unsigned long long)sid, (const void*)p, n, rv, sc->rx_emitted_in_pass);

        if (rv < 0) return FEED_ERR;

        adv = (size_t)rv + sc->rx_emitted_in_pass;
        if (adv > n) {
            /* safety belt, should not be necessary */
            adv = n;
        }

        if (adv == 0) return FEED_OK_BLOCKED;

        sc->rx_off += adv;
    }

    /* Window fully consumed; if FIN was pending, deliver now. */
    if (sc->rx_off == sc->rx_len) {
        sc->rx_off = sc->rx_len = 0;
        if (sc->rx_fin_pending) {
            nghttp3_ssize rv = h3_stream_read_h3(sc, NULL, 0u, 1);

            sc->rx_fin_pending = NS_FALSE;
            sc->eof_seen = NS_TRUE;
            return rv < 0 ? FEED_ERR : FEED_EOF;
        }
    }
    return FEED_OK_PROGRESS;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_stream_read_into_hold --
 *
 *      Attempt to read additional QUIC stream data from OpenSSL into the
 *      stream's receive staging buffer (sc->rx_hold), but only if that
 *      buffer is currently empty.
 *
 *      This function performs a nonblocking read using SSL_read_ex() and
 *      interprets the result according to QUIC and HTTP/3 semantics:
 *
 *        - If data is read successfully, it updates rx_len and returns
 *          DRAIN_PROGRESS.
 *        - If SSL indicates WANT_READ or WANT_WRITE, it returns DRAIN_NONE
 *          (the caller should retry later).
 *        - If SSL signals EOF (SSL_ERROR_ZERO_RETURN), it marks either an
 *          immediate or deferred FIN depending on whether data was already
 *          buffered, and returns DRAIN_EOF.
 *        - Stream resets and connection-shutdown errors are logged at
 *          Ns_LogQuicDebug and reported as DRAIN_ERROR.
 *        - Any other error is logged via ossl_log_error_detail() and
 *          reported as DRAIN_ERROR.
 *
 * Results:
 *      Returns one of:
 *          DRAIN_PROGRESS - new bytes were read into rx_hold
 *          DRAIN_NONE     - no data available (WANT_* condition)
 *          DRAIN_EOF      - peer closed read side
 *          DRAIN_ERROR    - unrecoverable SSL or protocol error
 *
 * Side effects:
 *      - Advances internal rx_off/rx_len counters.
 *      - May set sc->rx_fin_pending or sc->eof_seen.
 *      - Calls nghttp3_conn_read_stream() if a FIN is delivered immediately.
 *      - Emits diagnostic logs about SSL and QUIC stream state.
 *
 *----------------------------------------------------------------------
 */
static H3DrainResultCode
h3_stream_read_into_hold(StreamCtx *sc, SSL *stream)
{
    ConnCtx *cc = sc->cc;
    size_t   nread;
    int      ok;

    if (sc->rx_len != sc->rx_off) {
        return DRAIN_PROGRESS; /* still have bytes to feed */
    }

    sc->rx_len = sc->rx_off = 0u;

    nread = 0u;
    ok = SSL_read_ex(stream, sc->rx_hold, sc->rx_cap, &nread);

    ossl_log_stream_and_conn_states(cc, stream, cc->h3ssl.conn,
                                    SSL_STREAM_STATE_OK,
                                    "drain after SSL_read");

    if (ok != 1) {
        int err = SSL_get_error(stream, ok);

        if (err == SSL_ERROR_WANT_READ
            || err == SSL_ERROR_WANT_WRITE) {
            return DRAIN_NONE;
        }

        if (ok == 0 && err == SSL_ERROR_ZERO_RETURN) {
            /*
             * EOF now: if nothing is buffered, deliver FIN immediately;
             * otherwise defer FIN until the buffered data is consumed.
             */
            if (sc->rx_len == 0u) {
                nghttp3_ssize rv = h3_stream_read_h3(sc, NULL, 0u, 1);

                sc->eof_seen = NS_TRUE;
                return rv < 0 ? DRAIN_ERROR : DRAIN_EOF;
            }

            sc->rx_fin_pending = NS_TRUE;
            return DRAIN_EOF;
        }

        {
            const unsigned long osslErr = ERR_peek_error();
            const int           reason = ERR_GET_REASON(osslErr);

            if (err == SSL_ERROR_SSL
                && osslErr != 0u
                && ERR_GET_LIB(osslErr) == ERR_LIB_SSL
                && (reason == SSL_R_PROTOCOL_IS_SHUTDOWN
                    || reason == SSL_R_STREAM_RESET)) {

                /*
                 * Stream resets and reads after connection shutdown
                 * are expected terminal conditions. Preserve the
                 * DRAIN_ERROR control flow for stream cleanup, but
                 * report these conditions only at debug severity.
                 */
                Ns_Log(Ns_LogQuicDebug,
                       "H3[%lld] stream drain stopped: %s",
                       (long long)sc->quic_sid,
                       reason == SSL_R_STREAM_RESET
                       ? "stream reset"
                       : "connection shutdown");

                ERR_clear_error();
            } else {
                ossl_log_error_detail(err, "h3_stream_drain");
            }
        }

        return DRAIN_ERROR;
    }

    if (nread == 0u) {
        return DRAIN_NONE;
    }

    sc->rx_len = nread;
    QuicNoteProgress(cc->dc);

    return DRAIN_PROGRESS;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_stream_advance_and_trim --
 *
 *      Advance nghttp3's write offset for a stream after successfully
 *      transmitting `nbytes` of payload, and trim the corresponding data
 *      from the stream's shared transmit buffer. This keeps nghttp3's
 *      internal flow control state synchronized with the application's
 *      queued output.
 *
 *      The function also checks whether trimming reaches end-of-body.
 *      When more transport work is required, it resumes the nghttp3
 *      stream and schedules a separate FIN pass. This resumption is
 *      suppressed when fin_accepted indicates that the accepted vector
 *      already concluded the QUIC stream.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      - Advances nghttp3's write offset via nghttp3_conn_add_write_offset().
 *      - Removes `nbytes` from the stream's pending transmit buffer.
 *      - If EOF-ready, resumes the nghttp3 stream and schedules a write
 *        pass to emit the FIN.
 *      - Produces detailed diagnostic logs about trimming and flow state.
 *
 *----------------------------------------------------------------------
 */
static inline void
h3_stream_advance_and_trim(StreamCtx *sc, int64_t sid, uint8_t *base, size_t nbytes, bool fin_accepted)
{
    ConnCtx *cc = sc->cc;

    /*
     * tx_pending and the nghttp3 connection are owned exclusively by
     * the H3/QUIC thread.
     */
    NS_TA_ASSERT_HELD(cc, affinity);

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] h3_stream_advance_and_trim ENTER bytes %ld",
           (long long)sc->cc->dc->iter, (long long)sc->quic_sid, nbytes);

    if (nbytes != 0u) {
        SharedTxStatus status;
        size_t         body_trimmed;

        nghttp3_conn_add_write_offset(cc->h3conn, sid, nbytes);

        body_trimmed = SharedTrimPendingFromVec(&sc->sh, base, nbytes);

        if (body_trimmed != 0u) {
            Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] h3_stream_advance_and_trim TRIM body %zu (vec len %zu)",
                   (long long)cc->dc->iter, (long long)sc->quic_sid, body_trimmed, (size_t)nbytes);
        } else {
            Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] h3_stream_advance_and_trim SKIP trim (framing/headers) %zu",
                   (long long)cc->dc->iter, (long long)sc->quic_sid, (size_t)nbytes);
        }

        status = SharedTxStatusRead(&sc->sh);

        Ns_Log(Ns_LogQuicDebug,
               "[%lld] H3[%lld] h3_stream_advance_and_trim:"
               " after trim queued %d pending %" PRIuz
               " closed_by_app %d bytes %" PRIuz,
               (long long)cc->dc->iter,
               (long long)sc->quic_sid,
               status.queued,
               status.pending_bytes,
               status.closed_by_app,
               nbytes);

        if (!fin_accepted && SharedTxStatusEOFReady(&status)) {
            nghttp3_conn_resume_stream(cc->h3conn, sid);

            h3_conn_mark_wants_write(cc, sc, "emit FIN");
            PollsetEnableWrite(cc->dc, sc->ssl, sc, "drained->EOF");
            Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] drained; scheduling EOF FIN",
                   (long long)cc->dc->iter, (long long)sc->h3_sid);
        }
    }
}

/*
 *----------------------------------------------------------------------
 *
 * h3_stream_skip_write_and_trim --
 *
 *      Advance nghttp3's write offset and optionally trim pending output
 *      data when a stream's outgoing vectors are skipped or discarded
 *      (for example, due to a stream reset, send-only restriction, or
 *      protocol shutdown). This ensures that nghttp3's flow-control
 *      accounting remains consistent even if no actual write occurs.
 *
 *      The function computes the total length of all provided nghttp3_vec
 *      entries, advances the corresponding write offset in nghttp3, and,
 *      if a StreamCtx is available, trims the same number of bytes from
 *      its pending transmit buffer. When the `fin` flag is set, it also
 *      notifies nghttp3 that the stream's write side has been closed.
 *
 * Arguments:
 *      cc      - Connection context owning the nghttp3 session.
 *      sc      - Optional stream context (may be NULL if unavailable).
 *      h3_sid  - Stream ID in nghttp3 space.
 *      vecs    - Array of nghttp3_vec segments being skipped.
 *      nvec    - Number of entries in `vecs`.
 *      fin     - Non-zero if this skip implies stream completion (FIN).
 *      reason  - Short textual reason for logging.
 *
 * Results:
 *      Returns an H3DiscardState bitmask:
 *          H3_DISCARD_NONE       - nothing advanced or finalized
 *          H3_DISCARD_ADVANCED   - nghttp3 offset advanced
 *          H3_DISCARD_FIN        - stream write side closed
 *
 * Side effects:
 *      - Calls nghttp3_conn_add_write_offset() and possibly
 *        nghttp3_conn_shutdown_stream_write().
 *      - May trim bytes from the shared pending transmit queue via
 *        SharedTrimPending().
 *      - Updates sc->io_state and sc->seen_io if applicable.
 *      - Produces detailed diagnostic logs for debugging.
 *
 *----------------------------------------------------------------------
 */
static H3DiscardState
h3_stream_skip_write_and_trim(ConnCtx *cc, StreamCtx *sc,
                              int64_t h3_sid, nghttp3_vec *vecs, int nvec,
                              int fin, const char *reason)
{
    NsTLSConfig   *dc   = cc->dc;
    size_t         total = 0;
    H3DiscardState out   = H3_DISCARD_NONE;

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] skip write: %s",
           (long long)dc->iter, (long long)h3_sid, reason);

    for (int i = 0; i < nvec; ++i) {
        total += vecs[i].len;
    }

    if (total > 0) {
        /* Advance nghttp3's write offset by however many bytes we're discarding. */
        nghttp3_conn_add_write_offset(cc->h3conn, h3_sid, total);
        out |= H3_DISCARD_ADVANCED;
    }

    if (sc == NULL) {
        /* No StreamCtx -> can't trim pending, but still honour FIN below. */
        Ns_Log(Warning, "[%lld] H3[%lld] skip/discard without StreamCtx; pending not trimmed",
               (long long)dc->iter, (long long)h3_sid);
        if (fin) {
            out |= H3_DISCARD_FIN;
        }
    } else {
        /* Trim only bytes we had exposed in data_reader (tx_pending). */
        if (total > 0) {
            size_t pend    = SharedPendingUnreadBytes(&sc->sh);   /* or SharedPendingLen(&sc->sh) */
            size_t to_trim = (total < pend) ? total : pend;

            if (to_trim) {
                (void)SharedTrimPending(&sc->sh, to_trim, /*drain*/NS_FALSE);
                sc->seen_io = NS_TRUE;
            }
        }

        if (fin) {
            uint32_t previous;

            previous = Ns_AtomicUint32FetchOrRelaxed(&sc->io_state, H3_IO_TX_FIN);

            if ((previous & H3_IO_TX_FIN) == 0u) {
                sc->seen_io = NS_TRUE;
                out |= H3_DISCARD_FIN;
            }
        }
    }

    if (fin) {
        /* Tell nghttp3 that this stream's write-side is done. */
        nghttp3_conn_shutdown_stream_write(cc->h3conn, h3_sid);
    }

    return out;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_stream_read_data_cb --
 *
 *      Supply outbound response-body data to nghttp3 for one HTTP/3
 *      stream. nghttp3 invokes this callback when it is ready to frame
 *      application data into HTTP/3 DATA frames.
 *
 *      This callback executes on the owning H3/QUIC thread. tx_pending
 *      is owned exclusively by that thread, while access to producer-owned
 *      tx_queued and tx_state is synchronized through the SharedStream
 *      interface.
 *
 *      Processing follows these rules:
 *
 *        - When the producer has closed the body and both queues are empty,
 *          return zero vectors with NGHTTP3_DATA_FLAG_EOF.
 *
 *        - When the stream has already supplied data during the current
 *          write step, defer further delivery with NGHTTP3_ERR_WOULDBLOCK.
 *
 *        - When tx_pending is empty and tx_queued contains data, transfer
 *          the queued chunks to the QUIC-thread-owned pending queue.
 *
 *        - Build nghttp3 vectors referencing the pending chunks without
 *          consuming them. The chunks remain valid until nghttp3 reports
 *          write progress and the QUIC thread trims tx_pending.
 *
 *        - Refresh producer-owned state before determining whether the
 *          returned vectors contain the final body data. A concurrent
 *          enqueue or close notification may have been coalesced with the
 *          resume pass currently being processed.
 *
 *        - When the returned vectors expose all remaining body data and
 *          the producer has closed the body, set NGHTTP3_DATA_FLAG_EOF so
 *          nghttp3 can send the final payload and FIN together.
 *
 * Arguments:
 *      conn              - nghttp3 connection handle (unused).
 *      stream_id         - HTTP/3 stream ID for which data is requested.
 *      vecs              - Output array describing readable buffers.
 *      veccnt            - Maximum number of entries in vecs.
 *      flags             - Output flags, possibly including
 *                          NGHTTP3_DATA_FLAG_EOF.
 *      conn_user_data    - ConnCtx associated with the connection.
 *      stream_user_data  - StreamCtx associated with the stream.
 *
 * Results:
 *      Returns:
 *
 *          > 0                       number of vectors produced
 *            0                       no vectors; EOF may be set
 *          NGHTTP3_ERR_WOULDBLOCK    retry in a later write pass
 *
 *      No other nghttp3 error is currently returned by this callback.
 *
 * Side effects:
 *      May transfer chunks from tx_queued to tx_pending, marks the stream
 *      as served during the current write step, writes flags and vecs, and
 *      emits diagnostic log messages. It does not consume pending data;
 *      consumption occurs after nghttp3 reports write progress.
 *
 *----------------------------------------------------------------------
 */
static nghttp3_ssize
h3_stream_read_data_cb(nghttp3_conn   *UNUSED(conn),
                       int64_t         stream_id,
                       nghttp3_vec    *vecs,
                       size_t          veccnt,
                       uint32_t       *flags,
                       void           *conn_user_data,
                       void           *stream_user_data)
{
    ConnCtx        *cc = conn_user_data;
    StreamCtx      *sc = stream_user_data;
    SharedStream   *ss;
    SharedTxStatus   status;

    assert(cc != NULL);
    assert(sc != NULL);

    /*
     * tx_pending is owned exclusively by the H3/QUIC thread. This callback
     * reads it directly when building vectors and obtaining snapshots.
     */
    NS_TA_ASSERT_HELD(cc, affinity);

    ss     = &sc->sh;
    status = SharedTxStatusRead(ss);

    Ns_Log(Ns_LogQuicDebug,
           "[%lld] H3[%lld] h3_stream_read_data_cb ENTER"
           " queued %d pending %" PRIuz " closed_by_app %d veccnt %zu",
           (long long)cc->dc->iter,
           (long long)stream_id,
           status.queued,
           status.pending_bytes,
           status.closed_by_app,
           veccnt);

    if (vecs == NULL || veccnt == 0) {
        return NGHTTP3_ERR_WOULDBLOCK;
    }

    /* EOF is ready once the producer has closed and both queues are empty. */
    if (SharedTxStatusEOFReady(&status)) {
        *flags = NGHTTP3_DATA_FLAG_EOF;

        Ns_Log(Ns_LogQuicDebug,
               "[%lld] H3[%lld] h3_stream_read_data_cb:"
               " EOF (producer closed, queues empty)",
               (long long)cc->dc->iter,
               (long long)stream_id);

        return 0;                   /* zero vectors plus EOF emits FIN */
    }

    if (sc->tx_served_this_step) {
        Ns_Log(Ns_LogQuicDebug,
               "[%lld] H3[%lld] h3_stream_read_data_cb:"
               " already tx_served_this_step"
               " (queued %d pending %" PRIuz " closed_by_app %d)",
               (long long)cc->dc->iter,
               (long long)sc->quic_sid,
               status.queued,
               status.pending_bytes,
               status.closed_by_app);

        *flags = 0u;
        return NGHTTP3_ERR_WOULDBLOCK;
    }

    /* Prime pending from queued if needed */
    if (status.pending_bytes == 0u && status.queued) {
        size_t moved = SharedSpliceQueuedToPending(ss, SIZE_MAX);

        if (moved > 0u) {
            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] H3[%lld] h3_stream_read_data_cb:"
                   " moved %" PRIuz " bytes queued -> pending",
                   (long long)cc->dc->iter,
                   (long long)stream_id,
                   moved);

            /*
             * Local post-splice view. A concurrent producer enqueue is
             * observed by the authoritative refresh before the EOF decision.
             */
            status.queued        = NS_FALSE;
            status.pending_bytes = moved;
        }
    }

    Ns_Log(Ns_LogQuicDebug,
           "[%lld] H3[%lld] h3_stream_read_data_cb:"
           " pending bytes %" PRIuz,
           (long long)cc->dc->iter,
           (long long)stream_id,
           status.pending_bytes);

    /* Nothing to send right now. */
    if (status.pending_bytes == 0u) {
        *flags = 0;
        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] h3_stream_read_data_cb: no data, would block", (long long)cc->dc->iter, (long long)stream_id);
        return NGHTTP3_ERR_WOULDBLOCK;

    } else {
        size_t out;
        size_t offered = 0u;
        size_t i;

       out = SharedBuildVecsFromPending(ss, vecs, veccnt);

        for (i = 0u; i < out; i++) {
            offered += vecs[i].len;
        }

        /*
         * Refresh producer-owned state before deciding whether these vectors
         * carry the final body data. A producer notification may have been
         * coalesced with the current resume pass.
         *
         * The acquire load observes queued and closed transitions published
         * through release-ordered tx_state updates. Thread affinity protects
         * the direct read of tx_pending.
         */
        status = SharedTxStatusRead(ss);

        /*
         * The offered-byte test is important when veccnt is too small to
         * represent all pending chunks.
         */
        if (out > 0u
            && status.closed_by_app
            && !status.queued
            && offered == status.pending_bytes) {
            *flags = NGHTTP3_DATA_FLAG_EOF;
        } else {
            *flags = 0;
        }

        Ns_Log(Ns_LogQuicDebug,
               "[%lld] H3[%lld] h3_stream_read_data_cb:"
               " returning %zu vecs, %zu bytes"
               " (queued %d pending %" PRIuz " closed_by_app %d EOF %d)",
               (long long)cc->dc->iter,
               (long long)stream_id,
               out,
               offered,
               status.queued,
               status.pending_bytes,
               status.closed_by_app,
               (*flags & NGHTTP3_DATA_FLAG_EOF) != 0u);

        sc->tx_served_this_step = NS_TRUE;

        return (nghttp3_ssize)out;
    }
}


/*======================================================================
 * Function Implementations: HTTP/3 Submit/Resume & Lifecycle
 *======================================================================
 */

/*
 *----------------------------------------------------------------------
 *
 * h3_stream_submit_ready_headers --
 *
 *      Submit a prepared HTTP/3 response header block for the specified
 *      stream. The function verifies the shared header-ready notification,
 *      logs the outgoing headers, and calls
 *      nghttp3_conn_submit_response() to enqueue the HEADERS frame.
 *
 *      Responses which permit a body are submitted with sc->data_reader.
 *      Header-only responses, such as responses to HEAD requests and
 *      responses with status 204 or 304, are submitted without a data
 *      reader. Stream conclusion is handled later by the regular nghttp3
 *      write path after it reports the final HEADERS frame.
 *
 *      This function is normally called by h3_conn_write_step() after the
 *      application has prepared the response headers and published them
 *      through SharedHdrsSetReady(). Headers are submitted at most once
 *      per stream.
 *
 * Results:
 *      Returns 0 when the headers were submitted successfully or had
 *      already been submitted. Returns -1 when the published header block
 *      is incomplete or nghttp3_conn_submit_response() fails. Errors are
 *      logged internally.
 *
 * Side effects:
 *      - Calls nghttp3_conn_submit_response().
 *      - Sets sc->hdrs_submitted after successful submission.
 *      - Frees sc->resp_nv after submission; the copied header bytes remain
 *        owned by sc->resp_nv_store.
 *      - Clears the shared header-ready notification.
 *      - Enables write interest so the QUIC thread can emit the resulting
 *        HEADERS frame.
 *
 * Synchronization:
 *      The producer completes the response-header fields before calling
 *      SharedHdrsSetReady(). SharedHdrsIsReady() acquires the corresponding
 *      shared mutex and publishes those fields to the QUIC thread.
 *      Submission and cleanup of the published header block are owned by
 *      the QUIC thread.
 *
 *----------------------------------------------------------------------
 */
static int
h3_stream_submit_ready_headers(StreamCtx *sc)
{
    ConnCtx     *cc = sc->cc;
    NsTLSConfig *dc = cc->dc;
    bool         hdrs_submitted = Ns_AtomicUint32LoadRelaxed(&sc->hdrs_submitted) != 0u;
    int          rv;

    /*
     * The producer completes the response-header fields before calling
     * SharedHdrsSetReady(). SharedHdrsIsReady() acquires the corresponding
     * shared mutex and publishes those fields to the QUIC thread. Header
     * submission and cleanup are owned by the QUIC thread.
     */
    if (hdrs_submitted) {
        SharedHdrsClear(&sc->sh);
        return 0;
    }

    if (!SharedHdrsIsReady(&sc->sh)
        || sc->resp_nv == NULL
        || sc->resp_nvlen == 0u) {

        SharedHdrsClear(&sc->sh);
        return -1;
    }

    h3_headers_log_nv(sc, sc->resp_nv, sc->resp_nvlen, "submit_response");

    /*
     * Responses for which HTTP semantics prohibit a body, such as HEAD,
     * 204 and 304 responses, are submitted without a data reader. Responses
     * which permit a body retain the reader even when no data is currently
     * queued; the reader reports EOF after the producer has closed and its
     * queues are empty.
     *
     * Do not conclude the QUIC stream here. nghttp3 must emit HEADERS first
     * and report fin to h3_conn_write_step(), which performs the
     * transport-level conclusion.
     */
    rv = nghttp3_conn_submit_response(cc->h3conn,
                                      h3_stream_id(sc),
                                      sc->resp_nv,
                                      sc->resp_nvlen,
                                      sc->response_allow_body ? &sc->data_reader : NULL);

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] submit_response nv=%zu -> %s",
           (long long)dc->iter, (long long)sc->h3_sid, sc->resp_nvlen, rv == 0 ? "OK" : "ERROR");

    if (rv != 0) {
        SharedHdrsClear(&sc->sh);
        Ns_Log(Error, "[%lld] H3[%lld] nghttp3_conn_submit_response failed: %s",
               (long long)dc->iter, (long long)sc->h3_sid, nghttp3_strerror(rv));
        return -1;
    }

    cc->preserve_response = NS_TRUE;
    Ns_AtomicUint32StoreRelaxed(&sc->hdrs_submitted, 1u);

    /* We can free the array; backing bytes live in resp_nv_store */
    ns_free(sc->resp_nv);
    sc->resp_nv = NULL;
    sc->resp_nvlen = 0;

    SharedHdrsClear(&sc->sh);

    /*
     * Do not conclude the QUIC stream here. nghttp3 must emit the HEADERS
     * frame first and report fin to h3_conn_write_step(), which performs
     * transport-level conclusion.
     */

    /* Keep per-stream POLLOUT armed; frames are pending. */
    if (sc->ssl != NULL) {
        PollsetEnableWrite(dc, sc->ssl, sc, "submit_ready_headers");
    }

    return 0;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_stream_abort_response --
 *
 *      Abort response transmission for a bidirectional request stream.
 *      The caller must run on the owning QUIC thread with a valid
 *      stream SSL object.
 *
 *      Stop further response scheduling in nghttp3, attempt a QUIC
 *      stream reset with the supplied application error code, and
 *      publish the local terminal state. The reason identifies the
 *      abort in diagnostics and finalization.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Marks the shared response as aborted, clears header readiness
 *      and transport-blocked state, and wakes blocked producers.
 *      Logs transport-reset failures. Invokes normal finalization to
 *      disable write interest and schedule deferred cleanup, subject
 *      to the existing resource-lifetime checks.
 *
 *----------------------------------------------------------------------
 */
static void
h3_stream_abort_response(StreamCtx *sc, uint64_t errorCode,
                         const char *reason)
{
    ConnCtx              *cc = sc->cc;
    NsTLSConfig          *dc = cc->dc;
    SSL_STREAM_RESET_ARGS resetArgs = {
        .quic_error_code = errorCode
    };
    int                   ok;

    NS_TA_ASSERT_HELD(cc, affinity);
    assert(StreamCtxIsBidi(sc));
    assert(sc->ssl != NULL);

    SharedMarkAbortRequested(&sc->sh);
    SharedHdrsClear(&sc->sh);

    nghttp3_conn_shutdown_stream_write(cc->h3conn, h3_stream_id(sc));
    sc->transport_blocked = NS_FALSE;

    ERR_clear_error();
    ok = SSL_stream_reset(sc->ssl, &resetArgs, sizeof(resetArgs));
    if (ok != 1) {
        const unsigned long sslErr = ERR_peek_error();
        const char         *errorString =
            sslErr != 0u ? ERR_reason_error_string(sslErr) : NULL;

        Ns_Log(Error,
               "[%lld] H3[%lld] SSL_stream_reset failed (%s): "
               "lib=%d reason=%d (%s)",
               (long long)dc->iter,
               (long long)sc->quic_sid,
               reason,
               sslErr != 0u ? ERR_GET_LIB(sslErr) : 0,
               sslErr != 0u ? ERR_GET_REASON(sslErr) : 0,
               errorString != NULL ? errorString : "no OpenSSL error");
        ERR_clear_error();
    }

    /*
     * Publishing reset also stops sends and wakes blocked producers.
     * Finalization disables write interest and schedules deferred cleanup.
     */
    StreamCtxIoReset(sc);
    (void)h3_stream_maybe_finalize(sc, reason);
}

/*
 *----------------------------------------------------------------------
 *
 * h3_stream_drain --
 *
 *      Drain readable QUIC stream data into nghttp3, driving HTTP/3
 *      request or control frame processing. This function coordinates
 *      reading from OpenSSL's QUIC stream (SSL_read_ex) and feeding the
 *      resulting bytes into nghttp3_conn_read_stream(), taking into account
 *      flow control, deferred delivery, and early gating before SETTINGS.
 *
 *      It operates in a staged loop:
 *        1. Feed any buffered bytes already held in sc->rx_hold.
 *        2. If more data is available, read from the QUIC stream into the
 *           staging buffer (via h3_stream_read_into_hold()).
 *        3. Repeat until all buffered data has been consumed or no more
 *           bytes are available from OpenSSL.
 *
 *      For client-initiated unidirectional streams, the function invokes
 *      h3_stream_maybe_note_uni_type() to recognize stream purpose before
 *      decoding data. For bidirectional streams, data feeding can be gated
 *      until the peer's SETTINGS frame has been processed, to ensure proper
 *      synchronization.
 *
 * Results:
 *      Returns an H3DrainResultCode indicating stream state:
 *          DRAIN_PROGRESS - data read or fed successfully
 *          DRAIN_NONE     - no data currently available
 *          DRAIN_EOF      - stream reached end-of-file (FIN received)
 *          DRAIN_CLOSED   - stream context missing or already finished
 *          DRAIN_ERROR    - read or decode error occurred
 *
 * Side effects:
 *      - Calls SSL_read_ex() and nghttp3_conn_read_stream() as appropriate.
 *      - May update sc->rx_hold, rx_off, rx_len, and eof_seen flags.
 *      - Updates per-stream state and may trigger further nghttp3 processing.
 *      - Produces detailed logs for debugging stream-level flow.
 *
 *----------------------------------------------------------------------
 */
static H3DrainResultCode
h3_stream_drain(ConnCtx *cc, SSL *stream, uint64_t sid, const char *label)
{
    StreamCtx   *sc;
    int          gate_bidi;

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%llu] h3_stream_drain (%s)",
           (long long)cc->dc->iter, (unsigned long long)sid, label);

    if (stream == NULL) {
        return DRAIN_CLOSED;
    }

    sc = SSL_get_ex_data(stream, cc->dc->u.h3.sc_idx);
    if (sc == NULL || sc->eof_seen) {
        return DRAIN_CLOSED;
    }

    assert(sc->cc == cc);
    assert(sc->ssl == stream);
    assert(sc->quic_sid == sid);

    /*
     * Request streams cannot be passed to nghttp3 until the peer SETTINGS
     * frame has been processed. Leave their input buffered in OpenSSL and
     * disarm level-triggered read notification. on_recv_settings() schedules
     * these streams to be rearmed after the current nghttp3 callback returns.
     */
    gate_bidi = (StreamCtxIsBidi(sc) && !cc->settings_seen);

    if (gate_bidi) {
        sc->waiting_for_settings = NS_TRUE;
        PollsetDisableRead(cc->dc, stream, sc,
                           "request stream waiting for SETTINGS");
        return DRAIN_NONE;
    }

    StreamCtxRequireRxBuffer(sc);
    sc->rx_emitted_in_pass = 0;

    for (;;) {
        H3DrainResultCode dr;

        /* Feed any pending bytes first (unless gated) */
        if (!gate_bidi && sc->rx_off < sc->rx_len) {
            H3FeedResultCode fr;

            if (StreamCtxIsClientUni(sc)) {
                h3_stream_maybe_note_uni_type(sc, stream, sid);
            }

            fr = h3_stream_feed_pending(sc, sid);
            Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] h3_stream_drain h3_stream_feed_pending %s",
                   (long long)cc->dc->iter, (long long)sc->quic_sid, H3FeedResultCode_str(fr));

            if (fr == FEED_ERR)   return DRAIN_ERROR;
            if (fr == FEED_EOF)   return DRAIN_EOF;
            if (fr == FEED_OK_BLOCKED) return DRAIN_PROGRESS;  /* nghttp3 said rv==0 */

            /* FEED_OK_PROGRESS: keep looping to read more or feed more */
            if (gate_bidi) return DRAIN_PROGRESS; /* shouldn't happen, but be strict */
        }

        /* f we still have bytes staged (e.g., gated bidi), we can't read again. */
        if (sc->rx_off < sc->rx_len) return DRAIN_PROGRESS;

        /* Stage more from TLS if window empty */
        dr = h3_stream_read_into_hold(sc, stream);
        //Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] h3_stream_drain h3_stream_read_into_hold %s",
        //       (long long)cc->dc->iter, (long long)sc->quic_sid, H3DrainResultCode_str(dr));
        if (dr == DRAIN_ERROR || dr == DRAIN_EOF || dr == DRAIN_NONE) {
            return dr;
        }

        /* dr == DRAIN_PROGRESS: we have fresh bytes */
        if (gate_bidi) {
            return DRAIN_PROGRESS;
        }
    }
}

/*
 *----------------------------------------------------------------------
 *
 * h3_stream_maybe_finalize --
 *
 *      Drive the finalization process of an HTTP/3 stream and ensure that
 *      write interest (W) is managed consistently in terminal states. This
 *      function is designed to prevent "sticky" write events and ensures that
 *      FIN emission and cleanup are always performed safely within the owning
 *      thread.
 *
 * Rationale:
 *      - RESET first: If the stream is already in a reset state
 *        (H3_IO_RESET), we immediately drop write interest and, if the RX
 *        side is closed or there's nothing left to send, mark the stream as
 *        dead. This avoids lingering EW flags in terminal states.
 *
 *      - Empty FIN emission: When the application has closed its
 *        output and no queued or pending body data remains, an empty
 *        FIN is emitted if the transmit side has not already been
 *        concluded. This keeps FIN generation in a single place.
 *
 *      - Interest gating: W events are only armed if `H3_TX_WRITABLE(sc)` is
 *        NS_TRUE. This guarantees we never re-arm EW if our local state
 *        considers TX already closed.
 *
 *      - Single arm/disarm decision: The final write-interest decision is
 *        deferred until after any FIN attempt, so we don't flap W within the
 *        same scheduling tick.
 *
 * Returns:
 *      NS_TRUE  - The stream is fully finalized and has been marked dead.
 *      NS_FALSE - The stream is still active or awaiting further I/O.
 *
 * Side Effects:
 *      May emit an empty FIN frame via SSL_write_ex2().
 *      May enable or disable W events for the stream.
 *      May mark the stream dead when both TX and RX are closed.
 *
 *----------------------------------------------------------------------
 */

static bool
h3_stream_maybe_finalize(StreamCtx *sc, const char *label)
{
    ConnCtx        *cc = sc->cc;
    NsTLSConfig    *dc = cc->dc;
    bool            finalized = NS_FALSE;
    bool           want_w_prev, has_tx, need_w;
    SharedTxStatus status;

    NS_TA_ASSERT_HELD(cc, affinity);

    status = SharedTxStatusRead(&sc->sh);
    has_tx = SharedTxStatusHasData(&status);

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] h3_stream_maybe_finalize called %s (%s)",
           (long long)dc->iter, (long long)sc->quic_sid, H3StreamKind_str(sc->kind), label);

    /* --- hard terminal? handle RESET first --- */
    if (H3_IO_HAS(sc, H3_IO_RESET)) {
        /* A writer parked on logical stream writability must observe reset. */
        SharedSendWakeBlocked(&sc->sh);
        PollsetDisableWrite(dc, sc->ssl, sc, "h3_stream_maybe_finalize: reset");
        if (H3_RX_CLOSED(sc) || !has_tx) {
            PollsetMarkDead(cc, sc->ssl, "h3_stream_maybe_finalize: reset");
            finalized = NS_TRUE;
        }
        Ns_Log(Ns_LogQuicDebug, "[%lld] h3_stream_maybe_finalize %p %s %s RESET returns %d",
               (long long)dc->iter, (void*)sc->ssl, label, H3StreamKind_str(sc->kind), finalized);
        return finalized;
    }

    /* ---- lazy close path: only if we never concluded via nghttp3 ---- */
    if (StreamCtxIsServerUni(sc) && SharedTxStatusEOFReady(&status) && !H3_IO_HAS(sc, H3_IO_TX_FIN)) {
        int ok = SSL_stream_conclude(sc->ssl, 0);
        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] h3_stream_maybe_finalize %s %s stream_conclude returns %d",
               (long long)dc->iter, (long long)sc->quic_sid, label, H3StreamKind_str(sc->kind), ok);
        if (ok == 1) {
            H3_IO_SET(sc, H3_IO_TX_FIN);

        } else {
            int err = SSL_get_error(sc->ssl, ok);

            if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {
                /* try again in a later tick */
            } else if (err == SSL_ERROR_SSL) {
                unsigned long e = ERR_peek_error();
                if (ERR_GET_LIB(e) == ERR_LIB_SSL &&
                    ERR_GET_REASON(e) == SSL_R_PROTOCOL_IS_SHUTDOWN) {
                    /* peer already considers it closed - treat as FIN */
                    H3_IO_SET(sc, H3_IO_TX_FIN);
                    ERR_clear_error();
                }
            }
            /* IMPORTANT: no "hard failure"/RESET here */
        }
    }

    /* --- final write-interest decision for this tick --- */
    want_w_prev     = sc->wants_write;  /* one-shot snapshot */
    sc->wants_write = NS_FALSE;         /* clear one shot */

    /*
     * Keep W only while application data remains or a one-shot write
     * request was pending. FIN generation is scheduled via the resume ring.
     */
    need_w = has_tx || want_w_prev;

    Ns_Log(Ns_LogQuicDebug,
           "[%lld] H3[%lld] h3_stream_maybe_finalize"
           " reads sc->wants_write %d need_w %d"
           " has_tx %d (queued %d pending %" PRIuz ")",
           (long long)dc->iter,
           (long long)sc->quic_sid,
           want_w_prev,
           need_w,
           has_tx,
           status.queued,
           status.pending_bytes);

    if (need_w) {
        Ns_Log(Ns_LogQuicDebug,
               "[%lld] H3[%lld] h3_stream_maybe_finalize:"
               " need W: closed_by_app %d io_state %.2x",
               (long long)dc->iter,
               (long long)sc->quic_sid,
               status.closed_by_app,
               H3_IO_STATE(sc));
        PollsetEnableWrite(dc, sc->ssl, sc, "h3_stream_maybe_finalize: need W");
    } else if (sc->seen_io) {
        PollsetDisableWrite(dc, sc->ssl, sc, "h3_stream_maybe_finalize: idle");
    }

    /* ---- reap using our own flags + buffers ---- */
    if (H3_BOTH_CLOSED(sc) && SharedTxStatusIsEmpty(&status)) {
        /* we're done with this BIDI stream */
        PollsetDisableRead (dc, sc->ssl, sc, "h3_stream_maybe_finalize: both-closed");
        PollsetDisableWrite(dc, sc->ssl, sc, "h3_stream_maybe_finalize: both-closed");
        PollsetMarkDead(cc, sc->ssl, "h3_stream_maybe_finalize: both-closed");
        return NS_TRUE;
    }

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] h3_stream_maybe_finalize %p %s %s returns %d",
           (long long)dc->iter, (long long)sc->quic_sid, (void*)sc->ssl, label, H3StreamKind_str(sc->kind), finalized);

    return finalized;
}

/*
 *----------------------------------------------------------------------
 *
 * h3_stream_can_free --
 *
 *      Determine whether a stream's resources can be safely freed.
 *      A stream becomes eligible for cleanup once both the receive (RX)
 *      and transmit (TX) halves have completed (i.e., FIN observed on
 *      both sides), or if the stream has been reset due to an error or
 *      protocol condition.
 *
 * Results:
 *      Returns true if the stream may be freed, false otherwise.
 *
 *----------------------------------------------------------------------
 */
static inline bool h3_stream_can_free(const StreamCtx *sc) {
    uint32_t io_state = H3_IO_STATE(sc);
    return ((io_state & (H3_IO_RX_FIN|H3_IO_TX_FIN)) == (H3_IO_RX_FIN|H3_IO_TX_FIN))
        || (io_state & H3_IO_RESET);
}

/*
 *----------------------------------------------------------------------
 *
 * h3_stream_maybe_note_uni_type --
 *
 *      Detect and record the type of an incoming client-initiated
 *      unidirectional (uni) stream. HTTP/3 specifies that the first
 *      varint in such streams identifies its purpose - e.g.,
 *      CONTROL (0x00), QPACK encoder (0x02), QPACK decoder (0x03),
 *      or an unknown/extension type.
 *
 *      This function peeks at that leading varint without consuming it
 *      (i.e., without advancing sc->rx_off), stores the decoded type in
 *      sc->uni_type, and updates the connection context accordingly so
 *      the stream can be recognized later.
 *
 * Arguments:
 *      sc      - Stream context (must represent a client-initiated UNI stream).
 *      stream  - Associated SSL* QUIC stream handle.
 *      sid     - QUIC stream ID.
 *
 * Results:
 *      None (void). Updates the stream and connection context in place.
 *
 * Side effects:
 *      - Sets sc->type_consumed = true once type is decoded.
 *      - Records type-specific stream pointers in ConnCtx (e.g., client_control_ssl,
 *        client_qpack_enc_ssl, client_qpack_dec_ssl).
 *      - Marks sc->ignore_uni = true for QPACK or unknown/extension streams.
 *      - Does *not* advance rx_off; the type byte remains available to nghttp3.
 *
 *----------------------------------------------------------------------
 */
static void
h3_stream_maybe_note_uni_type(StreamCtx *sc, SSL *stream, uint64_t sid)
{
    if (StreamCtxIsClientUni(sc) && !sc->type_consumed && sc->rx_off < sc->rx_len) {
        size_t avail = sc->rx_len - sc->rx_off;
        size_t vtlen = quic_varint_len(sc->rx_hold[sc->rx_off]);

        if (vtlen > 0 && vtlen <= avail) {
            uint64_t stype = quic_varint_decode(sc->rx_hold + sc->rx_off, avail);
            ConnCtx *cc = sc->cc;

            sc->type_consumed = NS_TRUE;
            sc->uni_type = stype;

            if (stype == 0x00) {               /* CONTROL */
                cc->client_control_sid = sid;
                cc->client_control_ssl = stream;
            } else if (stype == 0x02) {        /* QPACK encoder */
                cc->client_qpack_enc_sid = sid;
                cc->client_qpack_enc_ssl = stream;
                sc->ignore_uni = NS_TRUE;
            } else if (stype == 0x03) {        /* QPACK decoder */
                cc->client_qpack_dec_sid = sid;
                cc->client_qpack_dec_ssl = stream;
                sc->ignore_uni = NS_TRUE;
            } else {
                sc->ignore_uni = NS_TRUE;      /* GREASE/unknown */
            }
            /* IMPORTANT: do NOT advance rx_off here; nghttp3 must see the type byte. */
        }
    }
}


/*
 *----------------------------------------------------------------------
 *
 * h3_conn_wake --
 *
 *      Wake the HTTP/3 listener loop after producer-side work has been
 *      queued. OpenSSL's QUIC poll integration does not provide an
 *      external trigger pipe or eventfd, so the driver uses its persistent
 *      waker socket to send a one-byte UDP datagram to the listener's
 *      bound address.
 *
 *      Wakeups are coalesced across all connections handled by this
 *      driver. The first producer sets waker_pending and sends a datagram;
 *      subsequent producers only enqueue their work while that notification
 *      remains pending. The listener clears waker_pending immediately
 *      before scanning the connection and resume queues.
 *
 * Arguments:
 *      arg - NsTLSConfig for the HTTP/3 driver, containing the persistent
 *            waker socket and listener address.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      - Atomically updates the driver-wide pending-wakeup state.
 *      - May send one dummy byte through the persistent waker socket.
 *      - Causes a blocked listener poll to resume processing queued work.
 *
 *----------------------------------------------------------------------
 */
static inline void
h3_conn_wake(void *arg)
{
    NsTLSConfig   *dc = arg;
    NsTLSH3Config *h3;

    assert(dc != NULL);
    h3 = &dc->u.h3;

    if (h3->waker_fd == NS_INVALID_SOCKET || h3->waker_addrlen == 0) {
        Ns_Log(Warning,
               "[%lld] H3: h3_conn_wake not initialized",
               (long long)dc->iter);

    } else {
        const bool send_wakeup =
            Ns_AtomicUint32ExchangeRelaxed(&h3->waker_pending, 1u) == 0u;

        if (send_wakeup) {
            const struct sockaddr *sa =
                (const struct sockaddr *)&h3->waker_addr;
            const unsigned char b = 0; /* not a QUIC header byte */
            int                 n;

            /*
             * This producer changed the driver-wide wake state from idle to
             * armed. Later producers only enqueue their work until the listener
             * disarms the waker immediately before its next shared-work scan.
             */
            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] H3: sending wake datagram",
                   (long long)dc->iter);

            n = (int)sendto(h3->waker_fd,
                            (const char *)&b, 1, 0,
                            sa, h3->waker_addrlen);

            if (n != 1) {
                const int error = ns_sockerrno;

                /*
                 * Allow a subsequent producer to retry the notification.
                 */
                Ns_AtomicUint32StoreRelaxed(&h3->waker_pending, 0u);

                Ns_Log(Warning,
                       "[%lld] H3: wake datagram failed: %s",
                       (long long)dc->iter,
                       ns_sockstrerror(error));
            }
        }
    }
}

/*
 *----------------------------------------------------------------------
 *
 * h3_stream_id --
 *
 *      Return the appropriate stream identifier to use in nghttp3 calls.
 *      Each StreamCtx tracks both a QUIC stream ID (quic_sid) and, once
 *      initialized, an nghttp3 stream ID (h3_sid). During the early setup
 *      phase, before nghttp3 assigns its own ID, h3_sid may still be
 *      negative. In that case, this helper falls back to the underlying
 *      QUIC stream ID.
 *
 * Arguments:
 *      sc - Stream context whose identifiers are queried.
 *
 * Results:
 *      Returns the nghttp3 stream ID if available (h3_sid >= 0),
 *      otherwise the QUIC stream ID as a fallback.
 *
 *----------------------------------------------------------------------
 */
static inline int64_t h3_stream_id(const StreamCtx *sc) {
    return sc->h3_sid >= 0 ? sc->h3_sid : (int64_t)sc->quic_sid;
}

/*======================================================================
 * Function Implementations: HTTP/3 Response Body Management
 *======================================================================
 */

/*
 *----------------------------------------------------------------------
 *
 * h3_response_allows_body --
 *
 *      Determine whether an HTTP/3 response with the given status code
 *      and request method is permitted to carry a message body.
 *
 *      Implements RFC 9110 rules:
 *        - HEAD responses never include a body.
 *        - 1xx (informational), 204 (No Content), and 304 (Not Modified)
 *          responses must not include a body.
 *        - Successful CONNECT (2xx) responses also omit a body.
 *
 * Results:
 *      NS_FALSE if a body is disallowed for this response,
 *      NS_TRUE otherwise.
 *
 *----------------------------------------------------------------------
 */
static inline bool
h3_response_allows_body(int status, const char *method)
{
    if (STREQ(method, "HEAD")) {
        return NS_FALSE;
    }

    /* RFC 9110: 1xx, 204, 304 never have a content */
    if ((status >= 100 && status < 200) || status == 204 || status == 304) {
        return NS_FALSE;                                    // RFC: no-body statuses
    }

    /* CONNECT successful responses (2xx) typically have no message body */
    if (STREQ(method, "CONNECT") && status >= 200 && status < 300) {
        return NS_FALSE;
    }
    return NS_TRUE;
}


/*======================================================================
 * Function Implementations: HTTP/3 Diagnostics / Stringifiers
 *======================================================================
 */

/*
 *----------------------------------------------------------------------
 *
 * H3DrainResultCode_str, H3FeedResultCode_str, H3StreamKind_str --
 *
 *      Utility functions returning human-readable string names for
 *      internal HTTP/3 enumerations used in diagnostics and logs.
 *
 *      - H3DrainResultCode_str(): Converts a H3DrainResultCode (result of
 *        draining received data) into a descriptive string.
 *
 *      - H3FeedResultCode_str(): Converts a H3FeedResultCode (result of
 *        feeding buffered data into nghttp3) into a descriptive string.
 *
 *      - H3StreamKind_str(): Converts a H3StreamKind enum (logical stream
 *        role such as control, QPACK, or request stream) into a symbolic
 *        label.
 *
 * Results:
 *      Returns a constant string identifying the respective enum value,
 *      or a fallback "UNKNOWN" string if the code is not recognized.
 *
 *----------------------------------------------------------------------
 */
static const char *H3DrainResultCode_str(H3DrainResultCode dr)
{
    switch (dr) {
    case DRAIN_NONE:     return "DRAIN_NONE";
    case DRAIN_PROGRESS: return "DRAIN_PROGRESS";
    case DRAIN_EOF:      return "DRAIN_EOF";
    case DRAIN_CLOSED:   return "DRAIN_CLOSED";
    case DRAIN_ERROR:    return "DRAIN_ERROR";
    }
    return "DRAIN_RESULT_UNKNOWN";
}
static const char *H3FeedResultCode_str(H3FeedResultCode fr)
{
    switch (fr) {
    case FEED_OK_PROGRESS: return "FEED_OK_PROGRESS";
    case FEED_OK_BLOCKED:  return "FEED_OK_BLOCKED";
    case FEED_EOF:         return "FEED_EOF";
    case FEED_ERR:         return "FEED_ERR";
    }
    return "FEED_RESULT_UNKNOWN";
}

static const char *H3StreamKind_str(H3StreamKind kind)
{
    switch (kind) {
    case H3_KIND_UNKNOWN:          return "H3_KIND_UNKNOWN";
    case H3_KIND_CTRL:             return "H3_KIND_CTRL";
    case H3_KIND_QPACK_ENCODER:    return "H3_KIND_QPACK_ENCODER";
    case H3_KIND_QPACK_DECODER:    return "H3_KIND_QPACK_DECODER";
    case H3_KIND_CLIENT_UNI:       return "H3_KIND_CLIENT_UNI";
    case H3_KIND_BIDI_REQ:         return "H3_KIND_BIDI_REQ";
    }
    return "STREAM_KIND_UNKNOWN";
}

/* H3 / nghttp3 allocator hooks */
/*
 *----------------------------------------------------------------------
 *
 * h3_malloc_cb, h3_free_cb, h3_calloc_cb, h3_realloc_cb --
 *
 *      Custom memory allocator hooks for nghttp3, wired to NaviServer's
 *      memory management layer. These callbacks allow nghttp3 to use
 *      ns_malloc/ns_free/ns_calloc/ns_realloc internally instead of the
 *      system allocator, ensuring consistent memory tracking and
 *      compatibility with NaviServer's runtime environment.
 *
 * Results:
 *      Return allocated or reallocated memory on success, or NULL on failure.
 *      h3_free_cb() releases previously allocated memory.
 *
 *----------------------------------------------------------------------
 */

static void *h3_malloc_cb(size_t size, void *UNUSED(user_data)) {
    return ns_malloc(size);
}

static void h3_free_cb(void *ptr, void *UNUSED(user_data)) {
    ns_free(ptr);
}

static void *h3_calloc_cb(size_t count, size_t size, void *UNUSED(user_data)) {
    return ns_calloc(count, size);
}

static void *h3_realloc_cb(void *ptr, size_t size, void *UNUSED(user_data)) {
    return ns_realloc(ptr, size);
}

/*======================================================================
 * Function Implementations: HTTP/3 nghttp3 Callbacks
 *======================================================================
 */

/*
 * on_recv_settings --
 *
 *      Handler for the nghttp3 callback of type 'nghttp3_recv_settings' (see
 *      https://nghttp2.org/nghttp3/types.html#c.nghttp3_callbacks).  Called
 *      when a peer's SETTINGS frame is received, updating local connection
 *      limits such as max_field_section_size and marking SETTINGS as
 *      processed.
 */
static int on_recv_settings(nghttp3_conn *UNUSED(conn),
                            const nghttp3_settings *s,
                            void *user_data)
{
    ConnCtx *cc = user_data;

    cc->client_max_field_section_size = s->max_field_section_size;
    cc->settings_seen = NS_TRUE;
    cc->settings_unblock_pending = NS_TRUE;

    Ns_Log(Ns_LogQuicDebug,
           "H3 on_recv_settings: max_field_section_size=%llu, "
           "qpack_max_dtable=%llu, qpack_blocked=%u",
           (unsigned long long)s->max_field_section_size,
           (unsigned long long)s->qpack_max_dtable_capacity,
           (unsigned)s->qpack_blocked_streams);
    return 0;
}

/*
 *----------------------------------------------------------------------
 *
 * on_begin_headers --
 *
 *      Handler for the nghttp3 callback of type 'nghttp3_begin_headers'
 *      (see https://nghttp2.org/nghttp3/types.html#c.nghttp3_callbacks).
 *      Invoked when a new HEADERS frame begins on a stream.  Initializes
 *      or retrieves the corresponding StreamCtx, installs its data reader
 *      callback, and associates the StreamCtx with the stream's user data
 *      via nghttp3_conn_set_stream_user_data().
 *
 *----------------------------------------------------------------------
 */
static int on_begin_headers(nghttp3_conn *UNUSED(conn), int64_t stream_id,
                            void *conn_ud, void *UNUSED(stream_user_data))
{
    ConnCtx   *cc = conn_ud;
    StreamCtx *sc = StreamCtxGet(cc, stream_id, 0);
    int        rv;

    if (sc == NULL) {
        Ns_Log(Ns_LogQuicDebug, "H3[%lld] on_begin_headers sc missing", (long long)stream_id);
        return NGHTTP3_ERR_NOMEM;
    }

    // Initialize only the essential parts here
    sc->h3_sid = stream_id;
    assert(sc->h3_sid == (int64_t)sc->quic_sid);

    memset(&sc->data_reader, 0, sizeof(sc->data_reader));
    sc->data_reader.read_data = h3_stream_read_data_cb;
    Ns_Log(Ns_LogQuicDebug, "H3[%lld] on_begin_headers set h3_stream_read_data_cb for stream_ctx %p", (long long)stream_id , (void*)sc);

    /*
     * Attach the sc to the stream user data
     */
    rv = nghttp3_conn_set_stream_user_data(cc->h3conn, stream_id, sc);
    //Ns_Log(Ns_LogQuicDebug, "H3 setting stream_user_data for %lld to %p", (long long)stream_id, (void*)sc);
    if (rv != 0) {
        /* cleanup resources */
        StreamCtxUnregister(sc);
        // Close the stream with error - new nghttp3 API uses two arguments
        nghttp3_conn_close_stream(cc->h3conn, stream_id, NGHTTP3_H3_INTERNAL_ERROR);
        return rv;
    }
    return 0;
}

/*
 *----------------------------------------------------------------------
 *
 * on_recv_header --
 *
 *      Handler for the nghttp3 callback of type 'nghttp3_recv_header'
 *      (see https://nghttp2.org/nghttp3/types.html#c.nghttp3_callbacks).
 *      Invoked for each name/value pair in a HEADERS frame.  Parses and
 *      stores pseudo-headers (e.g., :method, :path, :authority, :scheme)
 *      into the StreamCtx, and appends regular header fields into the
 *      request's header set.  Also tracks "Host" and "content-length"
 *      for HTTP/3 request handling.
 *
 *----------------------------------------------------------------------
 */

static int on_recv_header(nghttp3_conn *UNUSED(conn), int64_t UNUSED(stream_id), int32_t UNUSED(token),
                          nghttp3_rcbuf *name, nghttp3_rcbuf *value,
                          uint8_t UNUSED(flags), void *UNUSED(conn_user_data), void *stream_user_data)
{
    StreamCtx  *sc = stream_user_data;
    nghttp3_vec n = nghttp3_rcbuf_get_buf(name);
    nghttp3_vec v = nghttp3_rcbuf_get_buf(value);

    if (n.len > 0 && n.base[0] == ':') {
        /* Handle pseudo-headers */
        if (n.len == 7 && memcmp(n.base, ":method", 7)==0) {
            sc->method   = strndup((char*)v.base, v.len);

        } else if (n.len == 5 && memcmp(n.base, ":path",   5)==0) {
            sc->path = strndup((char*)v.base, v.len);

        } else if (n.len == 10 && memcmp(n.base, ":authority",10)==0) {
            sc->authority = strndup((char*)v.base, v.len);

        } else if (n.len == 7 && memcmp(n.base, ":scheme", 7)==0) {
            sc->scheme = strndup((char*)v.base, v.len);
        }
    } else {
        /* classical header fields, keep the fields in the chunks */
        Ns_Set *hdrs = SockEnsureReqHeaders(sc);

        if (n.len == 4 && memcmp(n.base, "host", 4) == 0) {
            sc->saw_host_header = NS_TRUE;

        } else if (n.len == 14 && memcmp(n.base, "content-length", 14) == 0) {
            long long cl = 0;

            for (size_t i = 0; i < v.len; i++) {
                if (v.base[i] >= '0' && v.base[i] <= '9') {
                    cl = cl * 10 + (v.base[i]-'0');
                } else {
                    cl = -1;
                    break;
                }
            }
            if (cl >= 0) {
                Sock *sockPtr = (Sock*)sc->nsSock;
                sockPtr->reqPtr->contentLength = (size_t)cl;
            }
        }

        /*
         * RFC 9114, Section 4.2.1: concatenate split Cookie fields
         * with "; " before passing them to the application.
         */
        if (n.len == 6 && memcmp(n.base, "cookie", 6) == 0) {
            int idx = Ns_SetFind(hdrs, "cookie");

            if (idx >= 0) {
                Tcl_DString ds;

                Tcl_DStringInit(&ds);
                Tcl_DStringAppend(&ds, Ns_SetValue(hdrs, (size_t)idx),
                                  TCL_INDEX_NONE);
                Tcl_DStringAppend(&ds, "; ", 2);
                Tcl_DStringAppend(&ds, (const char *)v.base, (TCL_SIZE_T)v.len);
                Ns_SetPutValueSz(hdrs, (size_t)idx, ds.string, ds.length);
                Tcl_DStringFree(&ds);

                return 0;
            }
        }
        Ns_SetPutSz(hdrs, (const char*)n.base, (TCL_SIZE_T)n.len,
                    (const char*)v.base, (TCL_SIZE_T)v.len);
    }
    return 0;
}

/*
 *----------------------------------------------------------------------
 *
 * on_end_headers --
 *
 *      Handler for the nghttp3 callback of type 'nghttp3_end_headers'
 *      (see https://nghttp2.org/nghttp3/types.html#c.nghttp3_callbacks).
 *      Invoked when all HEADERS for a stream have been received.
 *      Finalizes request setup by ensuring a valid Host header,
 *      parsing the request line, and logging request details.
 *      If no request body is expected, the request is dispatched
 *      immediately; otherwise, the function prepares for body
 *      reception, choosing between in-memory or temporary-file
 *      buffering depending on upload size limits.
 *
 *----------------------------------------------------------------------
 */
static int
on_end_headers(nghttp3_conn *UNUSED(conn), int64_t stream_id, int fin,
               void *conn_user_data, void *stream_user_data)
{
    ConnCtx     *cc = conn_user_data;
    StreamCtx   *sc = stream_user_data;
    NsTLSConfig *dc = cc->dc;
    Sock        *sockPtr = (Sock *)sc->nsSock;
    Request     *reqPtr;
    Ns_Set      *hdrs;
    bool         has_body;
    bool         has_content_length;
    char         peer[NS_IPADDR_SIZE];

    assert(sockPtr != NULL);

    Ns_Log(Debug, "H3[%lld] on_end_headers fin %d", (long long)stream_id, fin);

    /* Make sure we have an NsRequest + header set */
    hdrs   = SockEnsureReqHeaders(sc);
    reqPtr = sockPtr->reqPtr;
    (void)ns_inet_ntop((struct sockaddr *)&(sockPtr->sa), peer, NS_IPADDR_SIZE);

    /* Ensure Host header exists (map :authority -> Host if needed) */
    if (!sc->saw_host_header && sc->authority != NULL) {
        Ns_SetPutSz(hdrs, "host", 4, sc->authority, (TCL_SIZE_T)strlen(sc->authority));
        sc->saw_host_header = NS_TRUE;

    } else if (sc->authority != NULL) {
        const char *hostHeaderValue  = Ns_SetGetCmp(hdrs, "host", strcmp);
        if (hostHeaderValue != NULL && !STREQ(hostHeaderValue, sc->authority)) {
            Ns_Log(Warning, "H3[%lld] host header field '%s' differs from :authority '%s'",
                   (long long)stream_id, hostHeaderValue, sc->authority);
        }
    }

    {
        Ns_DList dl;
        size_t   count;

        Ns_DListInit(&dl);
        count = NsSetGetCmpDListAppend(hdrs, "content-length", NS_TRUE, strcmp, &dl, NS_FALSE);
        Ns_DListFree(&dl);
        has_content_length = count > 0;
        if (count > 1) {
            Ns_Log(Warning, "H3[%lld] multiple 'content-length' headers encountered",  (long long)stream_id);
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
    }

    if (sc->method == NULL || sc->path == NULL) {
        Ns_Log(Warning, "H3[%lld] on_end_headers: request must contain :method and :path",  (long long)stream_id);
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    } else if (STREQ(sc->method, "CONNECT")) {
        Ns_Log(Warning, "H3[%lld] on_end_headers: CONNECT method is not supported",  (long long)stream_id);
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }

    has_body = has_content_length && (reqPtr->contentLength > 0);
    {
        Tcl_DString  line;

        Tcl_DStringInit(&line);
        Tcl_DStringAppend(&line, sc->method, TCL_INDEX_NONE);
        Tcl_DStringAppend(&line, " ", 1);
        Tcl_DStringAppend(&line, sc->path, TCL_INDEX_NONE);
        /*
         * HTTP/3 has no wire request line. Use its implicit protocol
         * version "3.0" (RFC 9114, Section 4.3.1) in this internal
         * representation for logging and request introspection.
         */
        Tcl_DStringAppend(&line, " HTTP/3.0", 9);

        Ns_Log(Ns_LogQuicDebug, "H3[%lld] on_end_headers peer %s request line: %s",
               (long long)stream_id, peer, line.string);
        if (Ns_ParseRequest(&reqPtr->request, line.string, (size_t)line.length) != NS_OK) {
            Tcl_DStringFree(&line);
            Ns_Log(Warning, "H3[%lld] GET/HEAD fastpath: Ns_ParseRequest failed for peer %s '%s'",
                   (long long)stream_id, peer, line.string);
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
        Tcl_DStringFree(&line);
    }

    Ns_Log(Debug, "[%lld] H3 on_end_headers req %p line '%s'",
           (long long)dc->iter, (void*)sockPtr->reqPtr, sockPtr->reqPtr->request.line);

    if (Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
        Tcl_DString ds;

        Tcl_DStringInit(&ds);
        Ns_Log(Ns_LogQuicDebug, "H3[%lld] on_end_headers fin %d has_content_length %d reqPtr->contentLength %ld has_body %d peer %s %s",
               (long long)stream_id, fin, has_content_length, reqPtr->contentLength, has_body,
               peer, Ns_SetFormat(&ds, hdrs, NS_TRUE, "", ": "));
        Tcl_DStringFree(&ds);
    }

    reqPtr->coff    = 1;   /* "past headers"; any nonzero is OK */
    reqPtr->length  = 0;
    reqPtr->avail   = 0;
    reqPtr->content = NULL;
    reqPtr->next    = NULL;

    if (!has_body) {
        Ns_ReturnCode result;

        if (unlikely(!StreamCtxClaimDispatch(sc))) {
            Ns_Log(Warning,
                   "H3[%lld] request dispatch was already claimed",
                   (long long)stream_id);
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }

        Ns_Log(Ns_LogQuicDebug, "H3[%lld] on_end_headers, no body (sockPtr %p) ip %s",
               (long long)stream_id, (void*)sockPtr, peer);

        result = NsDispatchRequest(sockPtr);
        if (result != NS_TIMEOUT) {
            cc->preserve_response = NS_TRUE;
        }

        if (result == NS_OK) {
            /* Keep the dispatch claim. */

        } else if (result == NS_ERROR) {
            /*
             * Keep the claim: a terminal response such as 503 was staged.
             */
            Close((Ns_Sock *)sockPtr);
            return 0;

        } else {
            /*
             * NS_TIMEOUT: the complete request remains ready for a later
             * dispatch attempt.
             */
            assert(result == NS_TIMEOUT);
            /*
             * Ownership was retained by the driver. Undo the provisional claim
             * and keep the request ready for a later attempt.
             */
            H3_IO_CLEAR(sc, H3_IO_REQ_DISPATCHED);
            H3_IO_SET(sc, H3_IO_REQ_READY);

            return 0;
        }

    } else {
        /* Choose sink: memory for small bodies, temp file for larger/unknown */
        const Driver *drvPtr = sockPtr->drvPtr;

        if (drvPtr->maxinput > 0
            && reqPtr->contentLength > (size_t)drvPtr->maxinput) {
            sockPtr->flags |= NS_CONN_ENTITYTOOLARGE;
            Ns_Log(Warning, "H3: request too large, content-length=%" PRIuz
                   ", maxinput=%" TCL_LL_MODIFIER "d",
                   reqPtr->contentLength, drvPtr->maxinput);
            return NGHTTP3_ERR_CALLBACK_FAILURE; /* or stream-level 413 path */
        }

        sockPtr->tfile = NULL;
        sockPtr->tfd = NS_INVALID_FD;

        Ns_Log(Ns_LogQuicDebug,
               "H3[%lld] on_end_headers request with body size %" PRIuz
               " maxupload %" TCL_LL_MODIFIER "d",
               (long long)stream_id, reqPtr->contentLength,
               drvPtr->maxupload);

        if (drvPtr->maxupload > 0
            && reqPtr->contentLength > (size_t)drvPtr->maxupload
            ) {
            size_t tfileLength = strlen(drvPtr->uploadpath) + 16u;

            sockPtr->tfile = ns_malloc(tfileLength);
            snprintf(sockPtr->tfile, tfileLength, "%s/%d.XXXXXX", drvPtr->uploadpath, sockPtr->sock);
            sockPtr->tfd = ns_mkstemp(sockPtr->tfile);
            Ns_Log(Ns_LogQuicDebug, "H3[%lld] on_end_headers fin %d has_body %d submit via fd %d", (long long)stream_id, fin, has_body, sockPtr->tfd);

            if (sockPtr->tfd == NS_INVALID_FD) {
                Ns_Log(Error, "SockRead: cannot create spool file with template '%s': %s",
                       sockPtr->tfile, strerror(errno));
                return NGHTTP3_ERR_CALLBACK_FAILURE;
            }
        } else {
        }
    }
    /*
     * If we receive content, and sockPtr->tfd != NS_INVALID_FD, spool to a
     * file, otherwise provide data in memory.
     */
    return 0;
}

/*
 *----------------------------------------------------------------------
 *
 * on_recv_data --
 *
 *      Handler for the nghttp3 callback of type 'nghttp3_recv_data'
 *      (see https://nghttp2.org/nghttp3/types.html#c.nghttp3_callbacks).
 *      Called when a DATA frame is received for a stream.  Appends the
 *      received payload either to the request's in-memory buffer or to
 *      a temporary file (if spooling is active), and updates the total
 *      body length.  When the declared content-length is fully received,
 *      marks the stream as ready for request dispatch (H3_IO_REQ_READY).
 *
 *----------------------------------------------------------------------
 */
static int on_recv_data(nghttp3_conn *UNUSED(conn), int64_t stream_id,
                        const uint8_t *data, size_t datalen,
                        void *conn_user_data, void *stream_user_data)
{
    ConnCtx   *cc = conn_user_data;
    StreamCtx *sc = stream_user_data;
    Sock      *sockPtr = (Sock *)sc->nsSock;
    Ns_Set    *hdrs    = SockEnsureReqHeaders(sc);
    Request   *reqPtr  = sockPtr->reqPtr;
    bool       has_content_length;
    int        result = 0;

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] on_recv_data datalen %ld  sc %p old sid %lld, new sid %lld (emitted_in_pass %ld)",
           (long long)cc->dc->iter, (long long)stream_id, datalen, (void*) sc, (long long)sc->h3_sid, (long long)stream_id, sc->rx_emitted_in_pass);
    sc->h3_sid = stream_id;

    if (datalen > 0) {
        const Driver *drvPtr = sockPtr->drvPtr;

        if (drvPtr->maxinput > 0) {
            size_t maxinput = (size_t)drvPtr->maxinput;

            if (datalen > maxinput || reqPtr->length > maxinput - datalen) {
                sockPtr->flags |= NS_CONN_ENTITYTOOLARGE;
                Ns_Log(Warning, "H3: request body exceeds maxinput=%" TCL_LL_MODIFIER "d",
                       drvPtr->maxinput);
                return NGHTTP3_ERR_CALLBACK_FAILURE; /* preferably reject/reset this stream */
            }
        }

        sc->rx_emitted_in_pass += datalen;
        if (sockPtr->tfd != NS_INVALID_FD) {
            ssize_t wr;
            Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] on_recv_data write to file %ld bytes", (long long)cc->dc->iter, (long long)sc->quic_sid, datalen);
            wr = ns_write(sockPtr->tfd, data, datalen);
            if (wr < 0 || (size_t)wr != datalen) {
                return NGHTTP3_ERR_CALLBACK_FAILURE;
            }
        } else {
            Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] on_recv_data append to buffer %ld bytes", (long long)cc->dc->iter, (long long)sc->quic_sid, datalen);
            Tcl_DStringAppend(&reqPtr->buffer, (const char*)data, (TCL_SIZE_T)datalen);
        }

        reqPtr->length += datalen;             /* total body bytes received */
    }

    has_content_length = Ns_SetFind(hdrs, "content-length") > -1;

    if (has_content_length && reqPtr->length >= reqPtr->contentLength) {
        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] on_recv_data sets H3_IO_REQ_READY",
               (long long)cc->dc->iter, (long long)stream_id);
        H3_IO_SET(sc, H3_IO_REQ_READY);
    }

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] on_recv_data received +%zu (total %ld/%ld) -> result %d",
           (long long)cc->dc->iter, (long long)sc->h3_sid, datalen, reqPtr->length, reqPtr->contentLength, result);

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * on_end_stream --
 *
 *      Handler for the nghttp3 callback of type 'nghttp3_end_stream'
 *      (see https://nghttp2.org/nghttp3/types.html#c.nghttp3_callbacks).
 *      Invoked when the peer signals the end of a stream (FIN).  Marks
 *      the receive half as finished (H3_IO_RX_FIN) and sets eof_seen,
 *      indicating that the request body is complete and ready for
 *      dispatch (H3_IO_REQ_READY).
 *
 *----------------------------------------------------------------------
 */
static int on_end_stream(nghttp3_conn *UNUSED(conn), int64_t stream_id,
                         void *UNUSED(conn_user_data), void *stream_user_data)
{
    StreamCtx *sc = stream_user_data;

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] on_end_stream", (long long)sc->cc->dc->iter, (long long)stream_id);
    assert(sc != NULL);

    /* Protocol-level end of the peer's send side */
    H3_IO_SET(sc, H3_IO_RX_FIN | H3_IO_REQ_READY);

    /* Provide eof_seen as an HTTP-layer "request complete" hint */
    sc->eof_seen = NS_TRUE;

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] on_end_stream sets H3_IO_REQ_READY",
           (long long)sc->cc->dc->iter, (long long)stream_id);

    return 0;
}

/*
 *----------------------------------------------------------------------
 *
 * on_acked_stream_data --
 *
 *      Handler for the nghttp3 callback of type 'nghttp3_acked_stream_data'
 *      (see https://nghttp2.org/nghttp3/types.html#c.nghttp3_callbacks).
 *      Called when a portion of previously sent stream data has been
 *      acknowledged by the peer.  Clears flow-control blockage flags and
 *      resumes the corresponding stream in nghttp3 to allow further data
 *      transmission.
 *
 *----------------------------------------------------------------------
 */
static int on_acked_stream_data(nghttp3_conn *UNUSED(conn),
                                int64_t stream_id,
                                uint64_t datalen,
                                void *conn_user_data,
                                void *stream_user_data)
{
    ConnCtx   *cc = conn_user_data;
    StreamCtx *sc = stream_user_data;

    Ns_Log(Ns_LogQuicDebug, "H3[%lld] on_acked_stream_data %llu bytes cc %p sc %p",
           (long long)stream_id, (unsigned long long)datalen,
           (void*) cc, (void*)sc);

    sc->flow_blocked = NS_FALSE;
    nghttp3_conn_resume_stream(cc->h3conn, h3_stream_id(sc));
    return 0;
}

/*
 *----------------------------------------------------------------------
 *
 * on_reset_stream --
 *
 *      Record an nghttp3 request to reset a malformed message. The
 *      enclosing read performs the reset and closes the nghttp3 stream
 *      after the callback returns. Other reset codes are unchanged.
 *
 * Results:
 *      Zero.
 *
 * Side effects:
 *      Marks a bidirectional stream for reset on the QUIC thread.
 *
 *----------------------------------------------------------------------
 */
static int
on_reset_stream(nghttp3_conn *UNUSED(conn), int64_t stream_id,
                uint64_t app_error_code, void *conn_user_data,
                void *stream_user_data)
{
    if (app_error_code == NGHTTP3_H3_MESSAGE_ERROR) {
        StreamCtx *sc = stream_user_data != NULL
            ? stream_user_data : StreamCtxGet(conn_user_data, stream_id, 0);

        if (sc != NULL && StreamCtxIsBidi(sc)) {
            sc->message_error_pending = NS_TRUE;
        }
    }

    return 0;
}

/*
 *----------------------------------------------------------------------
 *
 * on_stream_close --
 *
 *      Handler for the nghttp3 callback of type 'nghttp3_stream_close'
 *      (see https://nghttp2.org/nghttp3/types.html#c.nghttp3_callbacks).
 *      Invoked when a stream is fully closed (either normally or due to
 *      an application-level error).  Logs the closure and unregisters
 *      the associated StreamCtx to release per-stream resources.
 *
 *----------------------------------------------------------------------
 */
static int on_stream_close(nghttp3_conn *UNUSED(conn),
                           int64_t stream_id,
                           uint64_t app_error_code,
                           void *UNUSED(conn_user_data),
                           void *stream_user_data)
{
    StreamCtx *sc = stream_user_data;

    Ns_Log(Ns_LogQuicDebug, "H3[%lld] on_stream_close (app_error_code=%llu)",
           (long long)stream_id,
           (unsigned long long)app_error_code);

    /* A request can fail before nghttp3 attaches the StreamCtx. */
    if (sc != NULL) {
        StreamCtxIoSet(sc, H3_IO_TX_FIN);
        SharedSendWakeBlocked(&sc->sh);
        StreamCtxUnregister(sc);
    }

    return 0;
}

/*
 *----------------------------------------------------------------------
 *
 * on_deferred_consume --
 *
 *      Handler for the nghttp3 callback of type 'nghttp3_deferred_consume'
 *      (see https://nghttp2.org/nghttp3/types.html#c.nghttp3_callbacks).
 *      Called when nghttp3 notifies that previously deferred stream data
 *      has been consumed by the remote peer.  Trims the corresponding
 *      number of bytes from the stream's pending transmit buffer to
 *      release flow-control credit and maintain accurate accounting.
 *
 *----------------------------------------------------------------------
 */
static int on_deferred_consume(nghttp3_conn *UNUSED(conn),
                               int64_t stream_id,
                               size_t consumed,
                               void *UNUSED(conn_user_data),
                               void *stream_user_data)
{
    StreamCtx *sc = stream_user_data;
    size_t     actual_consumed;

    Ns_Log(Ns_LogQuicDebug, "H3[%lld] on_deferred_consume: consumed=%zu sc %p", (long long)stream_id, consumed, (void*)sc);

    if (sc == NULL || consumed == 0) {
        Ns_Log(Ns_LogQuicDebug, "H3[%lld] on_deferred_consume: aborting, no stream context", (long long)stream_id);
        return 0;
    }

    actual_consumed = SharedTrimPending(&sc->sh, consumed, /*drain*/NS_TRUE);

    if (actual_consumed != consumed) {
        Ns_Log(Warning, "H3[%lld] consumed %zu bytes from %zu available",
               (long long)stream_id, consumed, actual_consumed);
    }

    return 0;
}



/*======================================================================
 * Function Implementations: Connection Context (ConnCtx) Lifecycle
 *======================================================================
 */

/*
 *----------------------------------------------------------------------
 *
 * ConnCtxNew --
 *
 *      Allocate and initialize a new HTTP/3 connection context (ConnCtx)
 *      for the given OpenSSL QUIC connection.  This function sets up the
 *      per-connection stream hash table, initializes synchronization
 *      primitives, and prepares the shared state used for coordinating
 *      stream I/O and wakeups within the connection.
 *
 * Results:
 *      Returns a pointer to the newly allocated ConnCtx on success.
 *      Returns NULL if memory allocation fails (in which case the
 *      provided SSL connection is freed).
 *
 * Side effects:
 *      Initializes internal synchronization (mutex), the Tcl_HashTable
 *      for active streams, and the shared wake mechanism via
 *      SharedStateInit().  Takes ownership of the SSL* handle.
 *
 *----------------------------------------------------------------------
 */
static ConnCtx*
ConnCtxNew(NsTLSConfig *dc, SSL *conn)
{
    ConnCtx *cc = ns_calloc(1, sizeof(*cc));

    if (cc == NULL) {
        SSL_free(conn);
        return NULL;
    }

    Tcl_InitHashTable(&cc->streams, TCL_ONE_WORD_KEYS);

    /*
     * Mutex is borrowed from the pollset slot after registration.
     */
    cc->shared.lock = NULL;

    NS_TA_INIT(cc, affinity, "ConnCtx");
    NS_TA_HANDOFF(cc, affinity, "ConnCtx");

    /* initialize shared state for this connection */
    SharedStateInit(&cc->shared, h3_conn_wake, dc /* or something else */);

    cc->dc = dc;
    cc->h3ssl.conn = conn;
    cc->pidx = (size_t)-1;

    QuicMemStatsIncr(&quicMemStats.counters.connctx_new);

    return cc;
}

/*
 *----------------------------------------------------------------------
 *
 * ConnCtxFree --
 *
 *      Release resources held by a connection context (ConnCtx), including
 *      its stream hash table and shared state used for HTTP/3 coordination.
 *      This function does not free the ConnCtx structure itself - ownership
 *      of the memory remains with the caller.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Deletes the Tcl_HashTable of active streams and destroys the
 *      SharedState associated with the connection.  Logs the teardown
 *      event for diagnostic purposes.
 *
 *----------------------------------------------------------------------
 */
static void
ConnCtxFree(ConnCtx *cc)
{
    Ns_Log(Ns_LogQuicDebug,
           "[%lld] H3 ConnCtxFree for cc %p h3conn %p",
           (long long)cc->dc->iter,
           (void *)cc,
           (void *)cc->h3conn);

    assert(cc->h3conn == NULL);

    cc->shared.lock = NULL;
    cc->pidx        = (size_t)-1;

    Tcl_DeleteHashTable(&cc->streams);
    SharedStateDestroy(&cc->shared);

    QuicMemStatsIncr(&quicMemStats.counters.connctx_free);

    ns_free(cc);
}

/*
 *----------------------------------------------------------------------
 *
 * ConnCtxFreeH3 --
 *
 *      Destroy the nghttp3 connection state owned by a ConnCtx.
 *
 *      This function must be called only after all streams associated
 *      with the connection have been detached and before SSL_free() of
 *      the QUIC connection invokes the ConnCtx exdata destructor.
 *
 *      The operation is idempotent: when no nghttp3 connection is
 *      present, no action is taken.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Releases all resources owned by cc->h3conn, clears the pointer,
 *      and updates the HTTP/3 connection lifecycle counter.
 *
 *----------------------------------------------------------------------
 */
static void
ConnCtxFreeH3(ConnCtx *cc)
{
    if (cc->h3conn != NULL) {
        Ns_Log(Ns_LogQuicDebug,
               "[%lld] H3 deleting nghttp3 connection %p for cc %p",
               (long long)cc->dc->iter,
               (void *)cc->h3conn,
               (void *)cc);

        nghttp3_conn_del(cc->h3conn);
        cc->h3conn = NULL;

        QuicMemStatsIncr(&quicMemStats.counters.h3conn_free);
    }
}

/*======================================================================
 * Function Implementations: Stream Context (StreamCtx) Management
 *======================================================================
 */

/*
 *----------------------------------------------------------------------
 *
 * StreamCtxInit --
 *
 *      Initialize a StreamCtx to its empty state. Initialize response
 *      header storage, set the transmit state to TX_IDLE, mark the
 *      pollset index invalid, and clear the borrowed lock references.
 *      The SharedStream state is initialized separately when the stream
 *      is registered with its pollset slot.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Reinitializes all fields of the supplied StreamCtx.
 *
 *----------------------------------------------------------------------
 */
static void StreamCtxInit(StreamCtx *sc) {
    memset(sc, 0, sizeof(*sc));
    Tcl_DStringInit(&sc->resp_nv_store);
    sc->resp_nv       = NULL;
    sc->resp_nvlen    = 0;
    sc->tx_state = TX_IDLE;
    sc->h3_sid = -1;             /* fall back to quic_sid before nghttp3 attaches */
    sc->pidx = (size_t)-1;
    sc->lock    = NULL;          /* borrowed later from pollset slot */
    sc->sh.lock = NULL;          /* borrowed later from pollset slot */
    Ns_AtomicUint32Init(&sc->hdrs_submitted, 0u);
    Ns_AtomicUint32Init(&sc->io_state, 0u);
}


/*
 *----------------------------------------------------------------------
 *
 * StreamCtxFree --
 *
 *      Release all resources held by a StreamCtx, including dynamically
 *      allocated request/response fields, receive buffers, and transmission
 *      queues.  This function fully destroys the per-stream state and frees
 *      the StreamCtx structure itself.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      - Frees method, path, authority, and scheme strings.
 *      - Frees the response header buffer and nghttp3 name/value array.
 *      - Frees any allocated receive-side buffer.
 *      - Destroys the associated SharedStream state, including its
 *        queued and pending transmission chunks.
 *      - Releases an attached NaviServer socket.
 *      - Deallocates the StreamCtx.
 *
 *----------------------------------------------------------------------
 */
static void StreamCtxFree(StreamCtx *sc)
{
    Ns_Log(Ns_LogQuicDebug,
           "H3[%lld] StreamCtxFree %p %s hold buffer %p",
           (long long)sc->quic_sid,
           (void *)sc,
           H3StreamKind_str(sc->kind),
           (void *)sc->rx_hold);
    ns_free_const(sc->method);
    ns_free_const(sc->path);
    ns_free_const(sc->authority);
    ns_free_const(sc->scheme);
    Tcl_DStringFree(&sc->resp_nv_store);
    if (sc->resp_nv != NULL) {
        ns_free(sc->resp_nv);
        sc->resp_nv = NULL;
    }
    if (sc->nsSock != NULL) {
        QuicSockCtx *qctx = (QuicSockCtx *)sc->nsSock->arg;

        if (qctx != NULL) {
            qctx->sc = NULL;
        }

        //Ns_Log(Notice, "[%lld] StreamCtxFree SockRelease", (long long)sc->cc->dc->iter);
        NsSockRelease(sc->nsSock, NS_TRUE);
        sc->nsSock = NULL;
    }
    if (sc->rx_hold != NULL) {
        ns_free(sc->rx_hold);
    }

    SharedStreamDestroy(&sc->sh);
    QuicMemStatsIncr(&quicMemStats.counters.streamctx_free);
    ns_free(sc);
}

/*
 *----------------------------------------------------------------------
 *
 * StreamCtxFromSock --
 *
 *      Resolve and return the StreamCtx associated with the given Ns_Sock,
 *      if the socket belongs to an HTTP/3 (QUIC) stream.  This provides
 *      an O(1) lookup path using the QuicSockCtx stored in sock->arg.
 *
 * Results:
 *      Returns a pointer to the associated StreamCtx, or NULL if the
 *      socket is not tied to an HTTP/3 stream or has no StreamCtx yet.
 *
 * Side effects:
 *      - Emits diagnostic log messages describing the lookup result.
 *      - Performs non-null assertions on both dc and sock.
 *
 *----------------------------------------------------------------------
 */

static inline StreamCtx *
StreamCtxFromSock(NsTLSConfig *dc, Ns_Sock *sock)
{
    NS_NONNULL_ASSERT(dc != NULL);
    NS_NONNULL_ASSERT(sock != NULL);

    /*Ns_Log(Ns_LogQuicDebug, "StreamCtxFromSock sock %p dc %p arg %p",
      (void*)sock, (void*)dc, (void*)sock->arg);*/
    if (sock->arg != NULL) {
        QuicSockCtx *qctx = (QuicSockCtx *)sock->arg;

        Ns_Log(Ns_LogQuicDebug, "StreamCtxFromSock sock %p -> qctx %p sc %p",
               (void*)sock, (void*)qctx, (void*)qctx->sc);

        if (qctx != NULL && qctx->is_h3 && qctx->sc != NULL) {
            return qctx->sc;                   /* O(1) fast path */
        }
    }
    Ns_Log(Ns_LogQuicDebug, "StreamCtxFromSock sock %p -> sc %p",
           (void*)sock, (void*)NULL);

    return NULL;
}
/*
 *----------------------------------------------------------------------
 *
 * StreamCtxLookup --
 *
 *      Look up or create a StreamCtx entry in the given hash table by
 *      stream ID.  The QUIC or HTTP/3 stream ID is converted into a
 *      pointer key compatible with Tcl's one-word hash tables.
 *
 * Results:
 *      Returns a pointer to the Tcl_HashEntry corresponding to the
 *      given stream ID, or NULL if not found and create == 0.
 *
 * Side effects:
 *      If 'create' is nonzero and no entry exists, a new hash entry is
 *      created and inserted into the table.
 *
 *----------------------------------------------------------------------
 */
static Tcl_HashEntry *
StreamCtxLookup(Tcl_HashTable *ht, int64_t sid, int create) {
    int newEntry;
    const char *k = LONG2PTR(sid);
    return create
        ? Tcl_CreateHashEntry(ht, k, &newEntry)
        : Tcl_FindHashEntry(ht,  k);
}

/*
 *----------------------------------------------------------------------
 *
 * StreamCtxGet --
 *
 *      Retrieve the StreamCtx associated with a given QUIC or HTTP/3
 *      stream ID from the connection's stream hash table.  Optionally
 *      creates and initializes a new StreamCtx if it does not yet exist.
 *
 * Results:
 *      Returns a pointer to the StreamCtx for the given stream ID, or
 *      NULL if the stream does not exist and 'create' is false.
 *
 * Side effects:
 *      - When 'create' is nonzero and the entry does not exist, a new
 *        StreamCtx is allocated, initialized (StreamCtxInit), and linked
 *        to the connection's shared state via SharedStreamInit.
 *      - Inserts the StreamCtx into the connection's stream hash table.
 *      - Logs an error if called with an invalid (negative) stream ID.
 *
 *----------------------------------------------------------------------
 */
static StreamCtx *
StreamCtxGet(ConnCtx *cc, int64_t sid, int create) {
    Tcl_HashEntry *e;
    StreamCtx     *sc = NULL;

    if (sid < 0) {
        Ns_Log(Error, "H3: StreamCtxGet called with invalid stream ID: %lld", (long long)sid);
    } else {
        e = StreamCtxLookup(&cc->streams, sid, create);
        if (e != NULL) {
            sc = (StreamCtx *)Tcl_GetHashValue(e);
            if (sc == NULL && create) {
                sc = ns_calloc(1, sizeof(*sc));
                if (sc != NULL) {
                    QuicMemStatsIncr(&quicMemStats.counters.streamctx_new);
                    StreamCtxInit(sc);
                    SharedStreamInit(&sc->sh, &cc->shared, sid,
                                     cc->dc->u.h3.settings.sendqueuesize);
                    Tcl_SetHashValue(e, sc);
                }
            }
        }
    }
    return sc;
}

/*
 *----------------------------------------------------------------------
 *
 * StreamCtxRegister --
 *
 *      Create or retrieve a StreamCtx for the given QUIC stream ID and
 *      associate it with its SSL stream, connection context, and type
 *      (control, QPACK, bidi request, etc.).  For bidi request streams,
 *      this function also creates and attaches a new NsSock object via
 *      NsSockAccept() to integrate the stream into NaviServer's request
 *      handling pipeline.
 *
 * Results:
 *      A pointer to the initialized StreamCtx, or NULL when the stream
 *      context could not be created.
 *
 * Side effects:
 *      - Allocates and initializes a StreamCtx if it did not exist yet.
 *      - For H3_KIND_BIDI_REQ:
 *          * Creates a new NsSock and associates it with the stream.
 *          * Updates the QUIC connection's client bidi credit limit.
 *      - Updates stream metadata such as the SSL pointer, stream kind,
 *        stream identifiers, and back-reference to the connection context.
 *      - Logs acceptance and stream registration details.
 *
 *----------------------------------------------------------------------
 */
static StreamCtx *
StreamCtxRegister(ConnCtx *cc, SSL *s, uint64_t sid, H3StreamKind kind)
{
    StreamCtx *sc = StreamCtxGet(cc, (int64_t)sid, 1 /*create*/);

    if (sc != NULL) {
        sc->ssl         = s;
        sc->cc          = cc;
        sc->quic_sid    = sid;
        sc->kind        = kind;
        sc->nsSock      = NULL;

        switch (kind) {
        case H3_KIND_BIDI_REQ:
            {
                Ns_Driver   *drvPtr = cc->dc->driver;
                Ns_Time      now;
                QuicSockCtx *qctx;
                char         buffer[NS_IPADDR_SIZE];

                Ns_GetTime(&now);
                /*
                 * Get a fresh NsSock into sc->nsSock. Release happens via
                 * StreamCtxFree() unless dispatch ownership was transferred.
                 */
                NsSockAccept(drvPtr, SSL_get_fd(s), (Ns_Sock**)&sc->nsSock, &now, s);
                if (unlikely(sc->nsSock == NULL)) {
                    StreamCtxUnregister(sc);
                    StreamCtxFree(sc);
                    return NULL;
                }

                (void)ns_inet_ntop((const struct sockaddr *)&sc->nsSock->sa, buffer, NS_IPADDR_SIZE);
                Ns_Log(Ns_LogQuicDebug, "[%lld] H3 STREAM accept SockAccept returns sockPtr %p IP %s",
                       (long long)sc->cc->dc->iter, (void*)sc->nsSock, buffer);

                qctx = (QuicSockCtx *)sc->nsSock->arg;
                qctx->sc = sc;
                h3_conn_maybe_raise_client_bidi_credit(cc, sid);
                break;
            }
        case H3_KIND_CTRL:
        case H3_KIND_QPACK_ENCODER:
        case H3_KIND_QPACK_DECODER:
        case H3_KIND_CLIENT_UNI:
        case H3_KIND_UNKNOWN:
            break;
        }
    }
    return sc;
}

/*
 *----------------------------------------------------------------------
 *
 * StreamCtxUnregister --
 *
 *      Remove a StreamCtx from its parent connection's stream hash table
 *      and log the unregistration.  This is typically called when a QUIC
 *      or HTTP/3 stream is closed or reset and its associated resources
 *      should no longer be tracked.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      - Deletes the Tcl_HashEntry for the stream ID from the connection's
 *        stream table, if present.
 *      - Leaves the StreamCtx memory itself intact; freeing is performed
 *        separately by StreamCtxFree().
 *      - Emits a diagnostic log message showing stream IDs and SSL pointers.
 *
 *----------------------------------------------------------------------
 */
static void StreamCtxUnregister(StreamCtx *sc)
{
    ConnCtx       *cc;
    Tcl_HashEntry *e;

    NS_NONNULL_ASSERT(sc != NULL);

    cc = sc->cc;
    e = StreamCtxLookup(&cc->streams, (int64_t)sc->quic_sid, 0);

    Ns_Log(Ns_LogQuicDebug, "[%lld] StreamCtxUnregister sc %p ssl %p quic_sid %lld h3_sid %lld",
           (long long)cc->dc->iter, (void*)sc, (void*)sc->ssl, (long long)sc->quic_sid, (long long)sc->h3_sid);
    /* Unregister and free our per-stream context */
    if (e != NULL) {
        Tcl_DeleteHashEntry(e);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * StreamCtxRequireRxBuffer --
 *
 *      Ensure that the StreamCtx has an allocated receive buffer for
 *      reading incoming QUIC data.  If no buffer exists, this function
 *      allocates one with a default capacity and resets related
 *      receive-side state fields.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      - Allocates sc->rx_hold if it was NULL.
 *      - Initializes rx_cap, rx_len, rx_off, and rx_fin_pending.
 *      - May allocate up to 16 KB of memory (default buffer size).
 *
 *----------------------------------------------------------------------
 */
static void StreamCtxRequireRxBuffer(StreamCtx *sc)
{
    if (sc->rx_hold == NULL) {
        sc->rx_cap = 16384;                    /* maybe configurable ? */
        sc->rx_hold = ns_malloc(sc->rx_cap);
        sc->rx_len = sc->rx_off = 0;
        sc->rx_fin_pending = NS_FALSE;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * StreamCtxClaimDispatch --
 *
 *      Atomically mark a StreamCtx as having been dispatched for
 *      request handling, preventing duplicate dispatch attempts.
 *      Used to ensure that each HTTP/3 request stream is handed
 *      off to NaviServer's request processor exactly once.
 *
 * Results:
 *      Returns NS_TRUE if this call successfully marked the stream
 *      as dispatched, or NS_FALSE if it had already been dispatched.
 *
 * Side effects:
 *      - Sets the H3_IO_REQ_DISPATCHED flag in sc->io_state when not
 *        previously set.
 *
 *----------------------------------------------------------------------
 */
static inline bool
StreamCtxClaimDispatch(StreamCtx *sc)
{
    uint32_t previous;

    previous = Ns_AtomicUint32FetchOrRelaxed(&sc->io_state, H3_IO_REQ_DISPATCHED);

    return (previous & H3_IO_REQ_DISPATCHED) == 0u;
}

/*
 *----------------------------------------------------------------------
 *
 * StreamCtxDeliveryRefs --
 *
 *      Return the number of outstanding delivery references associated
 *      with the NaviServer socket currently attached to a stream.
 *
 *      The StreamCtx lock protects the sc->nsSock pointer while it is
 *      inspected and while the socket's delivery-reference count is
 *      obtained. This prevents the socket from being detached by the
 *      connection close path during the lookup.
 *
 * Results:
 *      The current delivery-reference count, or zero when the StreamCtx
 *      has no attached NaviServer socket.
 *
 * Side effects:
 *      Temporarily acquires sc->lock and the internal lock used by
 *      NsSockDeliveryRefs(). Does not modify the StreamCtx or socket.
 *
 *----------------------------------------------------------------------
 */
static unsigned int
StreamCtxDeliveryRefs(StreamCtx *sc)
{
    unsigned int refs = 0u;

    Ns_MutexLock(&sc->lock);
    if (sc->nsSock != NULL) {
        refs = NsSockDeliveryRefs(sc->nsSock);
    }
    Ns_MutexUnlock(&sc->lock);

    return refs;
}

/*
 *----------------------------------------------------------------------
 *
 * StreamCtx I/O-state helpers --
 *
 *      Access and update the atomic StreamCtx I/O-state bitmask.
 *      StreamCtxIoState() returns a snapshot, StreamCtxIoSet() and
 *      StreamCtxIoClear() atomically set or clear selected flags, and
 *      StreamCtxBothClosed() reports whether the stream was reset or
 *      both its receive and transmit sides have finished.
 *
 *      These operations use relaxed ordering. They synchronize only the
 *      flag word and do not publish or acquire unrelated stream state.
 *
 * Results:
 *      StreamCtxIoState() returns the current flag snapshot.
 *      StreamCtxBothClosed() returns NS_TRUE when the stream was reset
 *      or both H3_IO_RX_FIN and H3_IO_TX_FIN are set.
 *      The set and clear helpers return no value.
 *
 * Side effects:
 *      StreamCtxIoSet() and StreamCtxIoClear() modify the I/O-state
 *      flags atomically. The other helpers have no side effects.
 *
 *----------------------------------------------------------------------
 */
static inline uint32_t
StreamCtxIoState(const StreamCtx *sc)
{
    return Ns_AtomicUint32LoadRelaxed((Ns_AtomicUint32 *)&sc->io_state);
}

static inline void
StreamCtxIoSet(StreamCtx *sc, uint32_t bits)
{
    (void)Ns_AtomicUint32FetchOrRelaxed(&sc->io_state, bits);
}

static inline void
StreamCtxIoClear(StreamCtx *sc, uint32_t bits)
{
    (void)Ns_AtomicUint32FetchAndRelaxed(&sc->io_state, ~bits);
}

static inline bool
StreamCtxBothClosed(const StreamCtx *sc)
{
    uint32_t state = StreamCtxIoState(sc);

    return (state & H3_IO_RESET) != 0u
        || (state & (H3_IO_RX_FIN | H3_IO_TX_FIN))
           == (H3_IO_RX_FIN | H3_IO_TX_FIN);
}

/*
 *----------------------------------------------------------------------
 *
 * StreamCtxIoReset --
 *
 *      Mark a stream as reset and wake any writer parked on its logical
 *      send readiness. The terminal state is published before the wakeup
 *      so that the writer observes the reset on its next readiness or
 *      send operation and terminates without rearming the stream.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Atomically adds H3_IO_RESET to the stream I/O state and may signal
 *      the writer associated with the shared stream.
 *
 *----------------------------------------------------------------------
 */
static inline void
StreamCtxIoReset(StreamCtx *sc)
{
    StreamCtxIoSet(sc, H3_IO_RESET);
    SharedSendWakeBlocked(&sc->sh);
}

/*
 *----------------------------------------------------------------------
 *
 * StreamCtxIsServerUni / StreamCtxIsClientUni / StreamCtxIsBidi --
 *
 *      Convenience predicates identifying the type of HTTP/3 stream
 *      represented by a StreamCtx.  These helpers classify a stream as
 *      one of the following:
 *
 *          - Server-initiated unidirectional streams (control, QPACK encoder/decoder)
 *          - Client-initiated unidirectional streams
 *          - Bidirectional request/response streams
 *
 * Results:
 *      Each function returns NS_TRUE if the StreamCtx matches the
 *      corresponding type, or NS_FALSE otherwise.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static inline bool StreamCtxIsServerUni(const StreamCtx *sc)
{
    return (sc->kind == H3_KIND_CTRL
            || sc->kind == H3_KIND_QPACK_ENCODER
            || sc->kind == H3_KIND_QPACK_DECODER);
}

static inline bool StreamCtxIsClientUni(const StreamCtx *sc)
{
    return (sc->kind == H3_KIND_CLIENT_UNI);
}

static inline bool StreamCtxIsBidi(const StreamCtx *sc)
{
    return (sc->kind == H3_KIND_BIDI_REQ);
}

/*======================================================================
 * Function Implementations: Pollset and Event Handling Utilities
 *======================================================================
 */

/*
 *----------------------------------------------------------------------
 *
 * PollsetMutexFree --
 *
 *      Destroy a mutex owned by a pollset mutex list.  The DList free
 *      callback receives the stored Ns_Mutex handle as its data
 *      argument, while Ns_MutexDestroy() expects the address of such a
 *      handle.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Destroys the mutex and removes it from the global mutex registry.
 *
 *----------------------------------------------------------------------
 */
static void
PollsetMutexFree(void *arg)
{
    Ns_Mutex mutex = (Ns_Mutex)arg;

    if (mutex != NULL) {
        Ns_MutexDestroy(&mutex);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetInit --
 *
 *      Initialize the connection-level pollset data structures for an
 *      HTTP/3 (QUIC) listener. This prepares the dynamic lists used to
 *      track active connections and associated SSL poll items, and
 *      allocates the initial poll array used by the QUIC event loop.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      - Allocates memory for dc->u.h3.poll_items.
 *      - Initializes list heads (conns, ssl_items) and poll capacity.
 *      - Resets the first_dead slot marker.
 *
 *----------------------------------------------------------------------
 */
static void
PollsetInit(NsTLSConfig *dc)
{
    NsTLSH3Config *h3 = &dc->u.h3;

    Ns_DListInit(&h3->conns);
    Ns_DListInit(&h3->ssl_items);
    Ns_DListInit(&h3->mutex_items);
    Ns_DListInit(&h3->shared_mutex_items);
    Ns_DListInit(&h3->dead_items);

    Ns_DListSetFreeProc(&h3->mutex_items, PollsetMutexFree);
    Ns_DListSetFreeProc(&h3->shared_mutex_items, PollsetMutexFree);

    h3->poll_capacity = Ns_DListCapacity(&h3->ssl_items);
    h3->poll_items = ns_malloc(h3->poll_capacity * sizeof(SSL_POLL_ITEM));

    /* slot 0 placeholders */
    h3->first_dead = 0;
}


/*
 *----------------------------------------------------------------------
 *
 * PollsetFree --
 *
 *      Release all resources allocated for the HTTP/3 (QUIC) pollset
 *      associated with the given TLS configuration. This includes
 *      freeing the dynamically allocated poll item array and clearing
 *      the connection and SSL item lists.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      - Frees dc->u.h3.poll_items and resets its pointer and capacity.
 *      - Empties and deallocates the DLists for active connections and
 *        SSL items.
 *
 *----------------------------------------------------------------------
 */
static void
PollsetFree(NsTLSConfig *dc)
{
    NsTLSH3Config *h3 = &dc->u.h3;

    ns_free(h3->poll_items);
    h3->poll_items = NULL;
    h3->poll_capacity = 0;

    Ns_DListFree(&h3->ssl_items);
    Ns_DListFree(&h3->conns);
    Ns_DListFree(&h3->mutex_items);
    Ns_DListFree(&h3->shared_mutex_items);
    Ns_DListFree(&h3->dead_items);
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetEnsurePollCapacity --
 *
 *      Ensure that the poll item array (dc->u.h3.poll_items) has
 *      sufficient capacity to cover all SSL items currently tracked
 *      in the HTTP/3 (QUIC) pollset. If the required capacity exceeds
 *      the existing one, the array is reallocated and the newly added
 *      section is zero-initialized.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      - May reallocate dc->u.h3.poll_items to a larger buffer.
 *      - Updates dc->u.h3.poll_capacity accordingly.
 *      - Zeroes the newly allocated portion to maintain clean state.
 *
 *----------------------------------------------------------------------
 */
static inline void
PollsetEnsurePollCapacity(NsTLSConfig *dc)
{
    NsTLSH3Config *h3   = &dc->u.h3;
    size_t         need = Ns_DListCapacity(&h3->ssl_items);

    if (need > h3->poll_capacity) {
        const size_t old_capacity = h3->poll_capacity;

        h3->poll_items = ns_realloc(h3->poll_items, need * sizeof(*h3->poll_items));
        /* Zero-initialize the newly added tail */
        memset(&h3->poll_items[old_capacity], 0, (need - old_capacity) * sizeof(*h3->poll_items));

        h3->poll_capacity = need;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetCount --
 *
 *      Return the number of active entries currently in the HTTP/3
 *      (QUIC) pollset. The pollset uses npoll as an index of the last
 *      valid slot, so the effective count is npoll + 1. If npoll is
 *      uninitialized (set to -1), the count is zero.
 *
 * Results:
 *      The current number of active poll items.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static inline size_t
PollsetCount(const NsTLSConfig *dc)
{
    return (dc->u.h3.npoll == (size_t)-1) ? 0 : dc->u.h3.npoll+1;
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetPrint --
 *
 *      Diagnostic utility to log the current contents and layout of the
 *      HTTP/3 pollset. Each poll entry (connection or stream) is printed
 *      with its index, pointer, and an asterisk (*) if it is within the
 *      active npoll range.
 *
 *      When the 'skip' flag is true, consecutive empty stream slots are
 *      compressed in the output to reduce verbosity.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Produces verbose log output describing the current pollset
 *      entries and capacity for debugging and inspection.
 *
 *----------------------------------------------------------------------
 */
static void
PollsetPrint(NsTLSConfig *dc, const char *prefix, bool skip)
{
    bool last_stream_empty = NS_FALSE;

    if (!Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
        return;
    }

    Ns_Log(Ns_LogQuicDebug, "Pollset size %ld capacity %ld", dc->u.h3.npoll + 1, dc->u.h3.poll_capacity);

    for (size_t idx = 0; idx < dc->u.h3.poll_capacity; idx++) {
        if (!(skip && last_stream_empty)) {
            Ns_Log(Ns_LogQuicDebug, "   %s poll [%ld] %c s %p", prefix, idx,
                   idx <= dc->u.h3.npoll ? '*' : ' ',
                   (void*)(dc->u.h3.ssl_items.data[idx]));
        }
        last_stream_empty = (dc->u.h3.ssl_items.data[idx] == NULL);
    }
}


/*
 *----------------------------------------------------------------------
 *
 * PollsetDefaultConnErrors / PollsetDefaultStreamErrors --
 *
 *      Utility functions to augment a given event mask with default
 *      error and exception events for QUIC connections or streams.
 *
 *      - PollsetDefaultConnErrors() adds connection-level error bits
 *        (EC, ECD, ER, EW) to the supplied event mask.
 *      - PollsetDefaultStreamErrors() adds per-stream error bits
 *        (ER, EW) to the supplied event mask.
 *
 * Results:
 *      Returns the input event mask with additional default error bits set.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static inline uint64_t PollsetDefaultConnErrors(uint64_t ev) {
    return ev | SSL_POLL_EVENT_EC | SSL_POLL_EVENT_ECD
        | SSL_POLL_EVENT_ER | SSL_POLL_EVENT_EW;
}
static inline uint64_t PollsetDefaultStreamErrors(uint64_t ev) {
    return ev | SSL_POLL_EVENT_ER | SSL_POLL_EVENT_EW;
}


/*
 *----------------------------------------------------------------------
 *
 * PollsetAdd --
 *
 *      Add a single SSL* object (representing either a QUIC connection
 *      or a stream) to the HTTP/3 pollset with a caller-provided event
 *      mask and optional masking function.
 *
 *      This function assigns the SSL's poll descriptor, applies the
 *      specified event mask (or calls maskf() to adjust it), and logs
 *      diagnostic details such as stream kind and mask bits if a label
 *      is provided.
 *
 * Results:
 *      Returns the index of the newly added pollset entry.
 *
 * Side effects:
 *      - Extends dc->u.h3.ssl_items and dc->u.h3.poll_items if capacity
 *        is insufficient.
 *      - Updates dc->u.h3.npoll.
 *      - Emits a diagnostic log entry when 'label' is non-NULL.
 *
 *----------------------------------------------------------------------
 */
static size_t PollsetAdd(NsTLSConfig *dc, SSL *s, uint64_t events, PollsetMaskProc maskf,
                         const char *label, H3StreamKind kind)
{
    size_t          idx;
    NsTLSH3Config *h3;

    NS_NONNULL_ASSERT(dc != NULL);
    NS_NONNULL_ASSERT(s  != NULL);

    h3  = &dc->u.h3;
    idx = ++h3->npoll;

    assert(h3->ssl_items.size >= idx);

    if (h3->ssl_items.size < idx) {
        Ns_Log(Error,
               "[%lld] PollsetAdd gap: idx %zu npoll %zu "
               "ssl size %zu mutex size %zu shared-mutex size %zu",
               (long long)dc->iter,
               idx,
               h3->npoll,
               h3->ssl_items.size,
               h3->mutex_items.size,
               h3->shared_mutex_items.size);

    } else if (h3->ssl_items.size == idx) {
        Ns_Mutex mutex       = NULL;
        Ns_Mutex sharedMutex = NULL;
        Tcl_DString ds;

        Tcl_DStringInit(&ds);
        Ns_DStringPrintf(&ds, "%s:pollset:%" PRIuz, dc->driver->threadName, idx);

        Ns_MutexInit(&mutex);
        Ns_MutexSetName2(&mutex, ds.string, "item");

        Ns_MutexInit(&sharedMutex);
        Ns_MutexSetName2(&sharedMutex, ds.string, "shared");

        Tcl_DStringFree(&ds);

        /* Append in lockstep */
        Ns_DListAppend(&h3->ssl_items, s);
        Ns_DListAppend(&h3->mutex_items, mutex);
        Ns_DListAppend(&h3->shared_mutex_items, sharedMutex);

        PollsetEnsurePollCapacity(dc);

    } else {
        h3->ssl_items.data[idx] = s;
    }

    assert(h3->mutex_items.size > idx);
    assert(h3->shared_mutex_items.size > idx);
    assert(h3->ssl_items.data[idx] == s);

    h3->poll_items[idx].desc   = SSL_as_poll_descriptor(s);
    h3->poll_items[idx].events = maskf ? maskf(events) : events;

    if (Ns_LogSeverityEnabled(Ns_LogQuicDebug) && label != NULL) {
        Tcl_DString ds;

        Tcl_DStringInit(&ds);
        Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] %s %p %s mask %s",
               (long long)dc->iter, (long long)SSL_get_stream_id(s),
               label, (void*)s,
               kind == H3_KIND_UNKNOWN ? "conn" : H3StreamKind_str(kind),
               DStringAppendSslPollEventFlags(&ds, h3->poll_items[idx].events)
               );
        Tcl_DStringFree(&ds);
    }
    return idx;
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetAddConnection --
 *
 *      Add a QUIC connection (SSL*) to the HTTP/3 pollset using the
 *      default connection-level error mask. This ensures the connection
 *      is tracked for all relevant events (I/O and error conditions)
 *      within the main poll loop.
 *
 *      The function also links the corresponding ConnCtx to the
 *      active-connection list and stores its pollset index for later
 *      lookup.
 *
 * Results:
 *      Returns the pollset index of the newly added connection entry.
 *
 * Side effects:
 *      - Extends the pollset and the active connection list.
 *      - Records the poll index in the ConnCtx (cc->pidx).
 *      - Registers default connection error bits (EC, ECD, ER, EW).
 *
 *----------------------------------------------------------------------
 */
static inline size_t PollsetAddConnection(NsTLSConfig *dc, SSL *conn, uint64_t events) {
    ConnCtx *cc = SSL_get_ex_data(conn, dc->u.h3.cc_idx);
    size_t   idx = PollsetAdd(dc, conn, events, PollsetDefaultConnErrors, "PollsetAddConnection", H3_KIND_UNKNOWN);

    Ns_DListAddUnique(&dc->u.h3.conns, cc);
    cc->pidx        = idx;
    cc->shared.lock = (Ns_Mutex)dc->u.h3.shared_mutex_items.data[idx];

    assert(cc->shared.lock != NULL);

    //Ns_Log(Ns_LogQuicDebug, "[%lld] H3 connection added on idx %ld", (long long)dc->iter, idx);
    return idx;
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetAddStream --
 *
 *      Add a single QUIC stream (SSL*) to the HTTP/3 pollset using the
 *      default per-stream error mask. This function ensures that the
 *      stream is monitored for read/write and error events during the
 *      main polling cycle.
 *
 *      The associated StreamCtx is resolved via SSL_get_ex_data() and
 *      its pollset index (pidx) is updated for fast lookup and cleanup.
 *
 * Results:
 *      Returns the pollset index assigned to the new stream entry.
 *
 * Side effects:
 *      - Extends the pollset if additional capacity is required.
 *      - Records the poll index in the associated StreamCtx.
 *      - Registers default stream error bits (ER, EW).
 *
 *----------------------------------------------------------------------
 */

static inline size_t PollsetAddStream(NsTLSConfig *dc, SSL *stream, uint64_t events, H3StreamKind kind) {
    NsTLSH3Config *h3 = &dc->u.h3;
    StreamCtx     *sc = SSL_get_ex_data(stream, h3->sc_idx);
    size_t         idx = PollsetAdd(dc, stream, events, PollsetDefaultStreamErrors, "PollsetAddStream", kind);

    assert(sc != NULL);
    sc->pidx = idx;
    sc->lock = (Ns_Mutex)h3->mutex_items.data[idx];
    sc->sh.lock = (Ns_Mutex)h3->shared_mutex_items.data[idx];
    QuicMemStatsIncr(&quicMemStats.counters.add_stream);

    //Ns_Log(Ns_LogQuicDebug, "[%lld] H3 stream added on idx %ld", (long long)dc->iter, idx);
    return idx;
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetAddStreamRegister --
 *
 *      Create, initialize, and register a new HTTP/3 stream (SSL*) within
 *      the pollset and its corresponding StreamCtx. This function performs
 *      all necessary setup for QUIC stream lifecycle tracking and event
 *      polling.
 *
 * Results:
 *      Returns the initialized StreamCtx and transfers ownership of the
 *      SSL object to the pollset on success. On failure, returns NULL
 *      and leaves the SSL object owned by the caller.
 *
 * Side effects:
 *      Sets the stream to nonblocking mode and attaches driver data.
 *      On success, attaches the StreamCtx to the SSL object and adds
 *      the stream to the pollset. Logs setup errors.
 *
 *----------------------------------------------------------------------
 */
static StreamCtx *
PollsetAddStreamRegister(ConnCtx *cc, SSL *s, H3StreamKind kind)
{
    StreamCtx   *sc;
    NsTLSConfig *dc = cc->dc;
    uint64_t     mask = SSL_POLL_EVENT_ER | SSL_POLL_EVENT_EW;
    uint64_t     sid  = SSL_get_stream_id(s);

    if (sid == (uint64_t)-1) {
        Ns_Log(Error, "PollsetAddStreamRegister: no stream id for kind %s",
               H3StreamKind_str(kind));
        return NULL;
    }

    if (SSL_set_blocking_mode(s, 0) != 1 || SSL_set_app_data(s, dc) != 1) {
        Ns_Log(Error, "PollsetAddStreamRegister: cannot configure %s stream",
               H3StreamKind_str(kind));
        return NULL;
    }

    sc = StreamCtxRegister(cc, s, sid, kind);
    if (sc == NULL) {
        Ns_Log(Error, "PollsetAddStreamRegister: cannot register stream context for %s",
               H3StreamKind_str(kind));
        return NULL;
    }
    if (SSL_set_ex_data(s, dc->u.h3.sc_idx, sc) != 1) {
        Ns_Log(Error, "PollsetAddStreamRegister: cannot attach stream context for %s",
               H3StreamKind_str(kind));
        StreamCtxUnregister(sc);
        StreamCtxFree(sc);
        return NULL;
    }

    switch (kind) {
    case H3_KIND_CTRL:
    case H3_KIND_QPACK_ENCODER:
    case H3_KIND_QPACK_DECODER:
        /* Server-created uni streams are write-only from the server point of view */
        mask |= SSL_POLL_EVENT_W;
        break;

    case H3_KIND_CLIENT_UNI:
        /* Client-created uni streams are read-only from the server point of view */
        mask |= SSL_POLL_EVENT_R;
        break;

    case H3_KIND_BIDI_REQ:
        /* Client bidi request: we'll read request; add W later when we have a response */
        mask |= SSL_POLL_EVENT_R;
        break;

    case H3_KIND_UNKNOWN:
    default:
        /* Be conservative: read only until we know what it is */
        mask |= SSL_POLL_EVENT_R;
    }

    /* this should be the only place, where this function is called */
    PollsetAddStream(dc, s, mask, kind);

    return sc;
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetDetachStream --
 *
 *      Disable poll interest for a registered stream, remove it from
 *      the connection stream registry, and mark its pollset entry as
 *      dead. The associated SSL object is not freed by this function.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Read and write polling for the stream is disabled. The stream can
 *      no longer be found through the connection stream registry, and
 *      its pollset slot is marked dead for reclamation during the next
 *      pollset consolidation.
 *
 *----------------------------------------------------------------------
 */
static void
PollsetDetachStream(StreamCtx *sc, const char *reason)
{
    ConnCtx     *cc;
    NsTLSConfig *dc;
    SSL         *stream;

    cc     = sc->cc;
    dc     = cc->dc;
    stream = sc->ssl;

    StreamCtxIoReset(sc);
    PollsetDisableRead(dc, stream, sc, reason);
    PollsetDisableWrite(dc, stream, sc, reason);
    StreamCtxUnregister(sc);
    PollsetMarkDead(cc, stream, reason);
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetGetSlot --
 *
 *      Determine the pollset index (slot) associated with a given QUIC
 *      stream or connection. The function first attempts to return the
 *      cached index stored in the StreamCtx (pidx) for O(1) lookup.
 *      If the cached index is invalid or stale, it performs a linear
 *      search through the pollset to find the matching SSL pointer.
 *
 * Results:
 *      Returns the pollset index (0..npoll) if found, or (size_t)-1 if
 *      the stream is not currently present in the pollset.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static inline size_t
PollsetGetSlot(NsTLSConfig *dc, SSL *s, const StreamCtx *sc)
{
    //NS_NONNULL_ASSERT(sc != NULL);

    if (sc != NULL && sc->pidx != (size_t)-1 && dc->u.h3.ssl_items.data[sc->pidx] == (void*)s) {
        return sc->pidx;

    } else {
        /* fallback: get via search */
        size_t i;

        for (i = 0; i <= dc->u.h3.npoll; ++i) {
            if ((SSL *)dc->u.h3.ssl_items.data[i] == s) {
                return i;
            }
        }
    }
    return (size_t)-1;
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetGetEvents / PollsetSetEvents --
 *
 *      Utility accessors for retrieving and updating the active event mask
 *      of a given SSL stream or connection within the HTTP/3 pollset.
 *
 *      PollsetGetEvents() returns the currently registered event flags
 *      (e.g., read/write/error bits) for the specified SSL handle.
 *
 *      PollsetSetEvents() updates the event mask for the same, allowing
 *      dynamic reconfiguration of what conditions the poll loop monitors.
 *      Both functions use PollsetGetSlot() to locate the stream's index
 *      in the pollset, falling back gracefully if not found.
 *
 * Results:
 *      PollsetGetEvents() -> 64-bit event mask or 0 if not found.
 *      PollsetSetEvents() -> None.
 *
 * Side effects:
 *      PollsetSetEvents() mutates the stored event mask for the stream.
 *
 *----------------------------------------------------------------------
 */
static inline uint64_t
PollsetGetEvents(NsTLSConfig *dc, SSL *s, const StreamCtx *sc)
{
    size_t idx = PollsetGetSlot(dc, s, sc);
    if (idx != (size_t)-1) {
        return dc->u.h3.poll_items[idx].events;
    }
    return 0;
}

static inline void
PollsetSetEvents(NsTLSConfig *dc, SSL *s, const StreamCtx *sc, uint64_t events)
{
    size_t idx = PollsetGetSlot(dc, s, sc);
    if (idx != (size_t)-1) {
        dc->u.h3.poll_items[idx].events = events;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetUpdateEvents --
 *
 *      Atomically modify the poll event mask for a given QUIC connection
 *      or stream within the HTTP/3 pollset. This helper sets and clears
 *      event bits in-place, while always ensuring the appropriate error
 *      mask (H3_STREAM_ERR_MASK or H3_CONN_ERR_MASK) remains active.
 *
 *      This is typically used when dynamically adjusting interest in
 *      read/write readiness during QUIC or nghttp3 processing.
 *
 * Results:
 *      Returns the new effective 64-bit event mask after modification.
 *      Returns 0 if the stream or connection was not found in the pollset.
 *
 * Side effects:
 *      Updates the stored event mask in dc->u.h3.poll_items[idx].
 *      Logs may reflect resulting event transitions.
 *
 *----------------------------------------------------------------------
 */
static inline uint64_t
PollsetUpdateEvents(NsTLSConfig *dc, SSL *s, const StreamCtx *sc,
                    uint64_t set_bits, uint64_t clear_bits, const char *label)
{
    const uint64_t errmask = sc != NULL ? H3_STREAM_ERR_MASK : H3_CONN_ERR_MASK;
    const size_t   idx     = PollsetGetSlot(dc, s, sc);

    if (idx == (size_t)-1) {
        if (set_bits == 0u) {
            /*
             * Disabling interest after another cleanup path has already
             * detached the item is harmless and intentionally idempotent.
             */
            Ns_Log(Warning /*Ns_LogQuicDebug*/,
                   "PollsetUpdateEvents: item already detached while "
                   "clearing events"
                   " (sc=%p, ssl=%p, clear=0x%llx, reason='%s')",
                   (void *)sc, (void *)s,
                   (unsigned long long)clear_bits,
                   label);
        } else {
            /*
             * Rearming an item which is no longer in the pollset is a
             * lifecycle error.
             */
            Ns_Log(Warning,
                   "PollsetUpdateEvents: cannot enable events for "
                   "detached item"
                   " (sc=%p, ssl=%p, set=0x%llx, clear=0x%llx,"
                   " reason='%s')",
                   (void *)sc, (void *)s,
                   (unsigned long long)set_bits,
                   (unsigned long long)clear_bits,
                   label);
        }
        return 0u;
    } else {
        const uint64_t m = dc->u.h3.poll_items[idx].events;
        const uint64_t desired = ((m | errmask | set_bits) & ~clear_bits);

        if (desired != m) {
            dc->u.h3.poll_items[idx].events = desired;
        }
        return desired;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetEnableRead / PollsetDisableRead /
 * PollsetEnableWrite / PollsetDisableWrite --
 *
 *      Convenience wrappers around PollsetUpdateEvents() to toggle
 *      interest in read (R) and write (W) readiness for a given QUIC
 *      connection or HTTP/3 stream within the pollset.
 *
 *      These helpers make it easy for higher-level HTTP/3 logic
 *      (e.g., stream state machines, nghttp3 callbacks, or response
 *      writers) to dynamically adjust I/O event subscriptions without
 *      needing to manipulate bitmasks directly.
 *
 *      Each function logs the transition with contextual information
 *      (iteration counter, stream ID, stream kind, and a label).
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Modifies the event mask in dc->u.h3.poll_items to enable or
 *      disable read/write readiness notifications for the given stream.
 *
 *----------------------------------------------------------------------
 */
static inline void PollsetEnableRead(NsTLSConfig *dc, SSL *s, StreamCtx *sc) {
    (void)PollsetUpdateEvents(dc, s, sc, SSL_POLL_EVENT_R, 0, "PollsetEnableRead");
}
static inline void PollsetDisableRead(NsTLSConfig *dc, SSL *s, const StreamCtx *sc, const char *label) {
    Ns_Log(Ns_LogQuicDebug, "[%lld] H3 PollsetDisableRead %p %s %s",
           (long long)dc->iter, (void*)s, sc != NULL?H3StreamKind_str(sc->kind):"other", label);
    (void)PollsetUpdateEvents(dc, s, sc, 0, SSL_POLL_EVENT_R, "PollsetDisableRead");
}
static inline void PollsetEnableWrite(NsTLSConfig *dc, SSL *s, StreamCtx *sc, const char *label) {
    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%ld] PollsetEnableWrite %p %s %s",
           (long long)dc->iter, sc != NULL?(long)sc->quic_sid:-1, (void*)s, sc != NULL?H3StreamKind_str(sc->kind):"other", label);
    (void)PollsetUpdateEvents(dc, s, sc, SSL_POLL_EVENT_W, 0, label);
}
static inline void PollsetDisableWrite(NsTLSConfig *dc, SSL *s, StreamCtx *sc, const char *label) {
    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%ld] PollsetDisableWrite %p %s %s",
           (long long)dc->iter, sc != NULL?(long)sc->quic_sid:-1, (void*)s, sc != NULL?H3StreamKind_str(sc->kind):"other", label);
    (void)PollsetUpdateEvents(dc, s, sc, 0, SSL_POLL_EVENT_W, label);
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetUpdateConnPollInterest --
 *
 *      Update poll interest for a QUIC connection. OSB and OSU report
 *      capacity for creating locally initiated streams; they do not
 *      report network readiness or handshake progress.
 *
 *      The driver creates its required server-initiated unidirectional
 *      streams with SSL_STREAM_FLAG_ADVANCE after the handshake completes.
 *      It therefore has no deferred stream-creation request for which
 *      OSB or OSU must remain armed.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Keeps connection error events enabled and removes OSB/OSU from
 *      the connection's requested event mask.
 *
 *----------------------------------------------------------------------
 */
static inline void
PollsetUpdateConnPollInterest(ConnCtx *cc)
{
    (void)PollsetUpdateEvents(
        cc->dc, cc->h3ssl.conn, NULL,
        H3_CONN_ERR_MASK,
        SSL_POLL_EVENT_OSB | SSL_POLL_EVENT_OSU,
        "PollsetUpdateConnPollInterest");
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetHandleListenerEvents --
 *
 *      Drive OpenSSL's QUIC event loop for all registered listener SSL
 *      objects. This function should be called once per tick after
 *      processing poll results (so that any I/O-related events like IC,
 *      F, or EL are handled first), and also on poll timeouts to let
 *      OpenSSL perform timer-driven tasks such as Retry, loss recovery,
 *      or connection migration management.
 *
 *      Each listener socket is advanced via SSL_handle_events(), which
 *      performs nonblocking internal QUIC state machine work and may
 *      generate outbound packets.
 *
 * Results:
 *      Returns the number of listeners successfully processed by
 *      SSL_handle_events(). On error, logs diagnostic information
 *      including the OpenSSL library and reason codes.
 *
 * Side effects:
 *      - Drives internal OpenSSL QUIC timers and retransmission logic.
 *      - May generate outbound datagrams.
 *      - Emits diagnostic logs for each listener processed.
 *
 *----------------------------------------------------------------------
 */
static size_t
PollsetHandleListenerEvents(NsTLSConfig *dc, size_t poll_result_count)
{
    size_t i, nticked = 0;

    NS_NONNULL_ASSERT(dc != NULL);

    for (i = 0; i < dc->u.h3.nr_listeners; i++) {
        int  rc;
        SSL *ls = dc->u.h3.ssl_items.data[i];

        if (ls == NULL) {
            continue;
        }

        rc = SSL_handle_events(ls);   /* nonblocking; may generate egress */

        if (poll_result_count > 0) {
            Ns_Log(Ns_LogQuicDebug, "[%lld] SSL_handle_events in PollsetHandleListenerEvents listener %p => %d",
                   (long long)dc->iter, (void*)ls, rc);
        }

        if (rc < 0) {
            int l = ERR_GET_LIB(ERR_peek_error());
            int r = ERR_GET_REASON(ERR_peek_error());

            Ns_Log(Error, "H3 listener %p SSL_handle_events failed lib=%d reason=%d", (void*)ls, l, r);
        } else {
            nticked++;
        }
    }
    return nticked;
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetMarkDead --
 *
 *      Remove a QUIC connection or HTTP/3 stream (identified by its SSL*)
 *      from the active pollset and mark its slot as dead. This function
 *      clears the corresponding entry in dc->u.h3.ssl_items and resets
 *      its poll event mask, ensuring that the poll loop will no longer
 *      monitor the socket.
 *
 *      The lookup is optimized via back-references:
 *        1. Try StreamCtx::pidx or ConnCtx::pidx for a fast match.
 *        2. If not found, fall back to a linear scan of the pollset.
 *
 *      Once found, the entry is nulled out, its events cleared, and
 *      dc->u.h3.first_dead updated to track the earliest free slot.
 *      For connections, the function also removes the ConnCtx from
 *      the connection list (dc->u.h3.conns).
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      - Removes the SSL* entry from the pollset and disables its events.
 *      - Updates dc->u.h3.first_dead for potential reuse.
 *      - May modify the connection list if a ConnCtx is removed.
 *      - Produces detailed diagnostic logs, including slot index and reason.
 *
 *----------------------------------------------------------------------
 */
static void
PollsetMarkDead(ConnCtx *cc, SSL *ssl, const char *msg)
{
    NsTLSConfig   *dc  = cc->dc;
    NsTLSH3Config *h3  = &dc->u.h3;
    StreamCtx     *sc  = SSL_get_ex_data(ssl, h3->sc_idx);
    size_t         idx = (size_t)-1;

    //PollsetPrint(dc, "before del", NS_FALSE);

    /* Fast path via backrefs */
    if (sc != NULL
        && sc->pidx != (size_t)-1
        && sc->pidx <= h3->npoll
        && (SSL *)h3->ssl_items.data[sc->pidx] == ssl) {
        idx = sc->pidx;
        //Ns_Log(Ns_LogQuicDebug, "[%lld] PollsetMarkDead ssl %p: got idx %ld from cc", (long long)dc->iter, (void*)ssl, idx);
        sc->pidx = (size_t)-1;
    } else if (ssl == cc->h3ssl.conn
               && cc->pidx != (size_t)-1
               && cc->pidx <= h3->npoll
               && (SSL *)h3->ssl_items.data[cc->pidx] == ssl) {
        idx = cc->pidx;
        //Ns_Log(Ns_LogQuicDebug, "[%lld] PollsetMarkDead ssl %p: got idx %ld from cc", (long long)dc->iter, (void*)ssl, idx);
        cc->pidx = (size_t)-1;
    }

    /* Fallback: scan for entry with the ssl item */
    if (idx == (size_t)-1) {
        Ns_Log(Ns_LogQuicDebug, "[%lld] PollsetMarkDead ssl %p: scan for idx", (long long)dc->iter, (void*)ssl);
        for (size_t i = h3->nr_listeners; i < h3->npoll; ++i) {
            if ((SSL *)h3->ssl_items.data[i] == ssl) {
                idx = i;
                break;
            }
        }
        if (idx == (size_t)-1) {
            Ns_Log(Ns_LogQuicDebug, "[%lld] PollsetMarkDead: ssl %p not found (%s)",
                   (long long)dc->iter, (void*)ssl, msg != NULL ? msg : "");
            return;
        }
    }

    assert(idx != (size_t)-1);

    /* In case, we got a connection, remove it from the list of connections. */
    if (ssl == cc->h3ssl.conn) {
        QuicMemStatsIncr(&quicMemStats.counters.conn_mark_dead);
        Ns_DListDelete(&h3->conns, cc);
    } else {
        QuicMemStatsIncr(&quicMemStats.counters.stream_mark_dead);
        if (sc == NULL) {
            QuicMemStatsIncr(&quicMemStats.counters.stream_mark_dead_other);
        } else {
            switch (sc->kind) {
            case H3_KIND_BIDI_REQ:
                QuicMemStatsIncr(&quicMemStats.counters.stream_mark_dead_bidi_req);
                break;

            case H3_KIND_CTRL:
                QuicMemStatsIncr(&quicMemStats.counters.stream_mark_dead_control);
                break;

            case H3_KIND_QPACK_ENCODER:
                QuicMemStatsIncr(&quicMemStats.counters.stream_mark_dead_qpack_encoder);
                break;

            case H3_KIND_QPACK_DECODER:
                QuicMemStatsIncr(&quicMemStats.counters.stream_mark_dead_qpack_decoder);
                break;

            case H3_KIND_CLIENT_UNI:
                QuicMemStatsIncr(&quicMemStats.counters.stream_mark_dead_client_uni);
                break;

            case H3_KIND_UNKNOWN:
                QuicMemStatsIncr(&quicMemStats.counters.stream_mark_dead_unknown);
                break;
            }
        }
    }

    if (h3->ssl_items.data[idx] == ssl) {
        SSL *detached = h3->ssl_items.data[idx];

        /*
         * Remove the SSL object from the active pollset and retain it in the
         * independent dead-items list for deferred cleanup by PollsetSweep().
         * Drop cached stream pointers before the cleanup can free them.
         *
         * Clearing ssl_items preserves the convention that a NULL entry denotes
         * an inactive pollset slot. Poll interest is disabled and the earliest
         * inactive slot is recorded for later consolidation.
         */
        quic_conn_clear_stream_cache(cc, detached);
        Ns_DListAppend(&h3->dead_items, detached);

        h3->ssl_items.data[idx]    = NULL;
        h3->poll_items[idx].events = 0u;

        if (h3->first_dead == 0u || idx < h3->first_dead) {
            h3->first_dead = idx;
        }

        assert(h3->ssl_items.data[idx] == NULL);
        assert(h3->first_dead != 0u);
        assert(h3->first_dead <= idx);

        if (sc != NULL) {
            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] H3[%lld] PollsetMarkDead %p %s "
                   "at slot [%zu] (%s)",
                   (long long)dc->iter,
                   (long long)sc->quic_sid,
                   (void *)detached,
                   H3StreamKind_str(sc->kind),
                   idx,
                   msg != NULL ? msg : "");
        } else {
            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] PollsetMarkDead %p at slot [%zu] (%s)",
                   (long long)dc->iter,
                   (void *)detached,
                   idx,
                   msg != NULL ? msg : "");
        }
    } else {
        Ns_Log(Ns_LogQuicDebug,
               "[%lld] PollsetMarkDead %p redundant call (%s)",
               (long long)dc->iter,
               (void *)ssl,
               msg != NULL ? msg : "");
    }
    //PollsetPrint(dc, "after del", NS_FALSE);
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetReapConnection --
 *
 *      Detach all stream objects owned by the specified connection,
 *      mark the connection pollset entry as dead, and append the SSL
 *      objects to the supplied free list as capacity permits. Streams
 *      are appended before the connection so callers can free them in
 *      dependency order.
 *
 * Results:
 *      The updated number of entries in the free list.
 *
 * Side effects:
 *      All pollset entries owned by the connection are marked dead.
 *      Stream contexts are removed from the connection stream registry.
 *      No SSL objects are freed by this function.
 *
 *----------------------------------------------------------------------
 */
static void
PollsetReapConnection(NsTLSConfig *dc, ConnCtx *cc, const char *reason)
{
    size_t         i;
    SSL           *conn;
    NsTLSH3Config *h3 = &dc->u.h3;

    NS_NONNULL_ASSERT(cc != NULL);
    NS_NONNULL_ASSERT(reason != NULL);

    conn = cc->h3ssl.conn;

    /*
     * Mark all streams owned by this connection before marking the
     * connection itself.
     */
    for (i = h3->nr_listeners; i < PollsetCount(dc); i++) {
        SSL       *ssl = h3->ssl_items.data[i];
        StreamCtx *sc;

        if (ssl == NULL || ssl == conn) {
            continue;
        }

        sc = SSL_get_ex_data(ssl, h3->sc_idx);

        if (sc != NULL) {
            if (sc->cc == cc) {
                PollsetDetachStream(sc, reason);
            }
        } else {
            ConnCtx *owner = SSL_get_ex_data(ssl, h3->cc_idx);

            /*
             * Handle connection-owned SSL objects which do not have a
             * StreamCtx but are associated with this connection.
             */
            if (owner == cc) {
                PollsetMarkDead(cc, ssl, reason);
            }
        }
    }
    PollsetMarkDead(cc, conn, reason);
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetHasDeferredStreamForConn --
 *
 *      Determine whether the deferred-cleanup list contains a stream
 *      belonging to the specified QUIC connection.
 *
 *      A connection SSL object must not be freed while one of its stream SSL
 *      objects remains deferred, since the associated StreamCtx still refers
 *      to the connection context. This helper scans dead_items for such a
 *      stream.
 *
 * Results:
 *      NS_TRUE when a deferred stream belonging to the connection is found;
 *      otherwise, NS_FALSE.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static bool
PollsetHasDeferredStreamForConn(const NsTLSConfig *dc, const ConnCtx *cc)
{
    size_t               i;
    const NsTLSH3Config *h3 = &dc->u.h3;

    for (i = 0u; i < h3->dead_items.size; i++) {
        SSL *ssl = h3->dead_items.data[i];

        if (ssl != NULL) {
            StreamCtx *sc = SSL_get_ex_data(ssl, h3->sc_idx);

            if (sc != NULL && sc->cc == cc) {
                return NS_TRUE;
            }
        }
    }

    return NS_FALSE;
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetSweep --
 *
 *      Post-loop sweeper that runs once per event-loop tick, before
 *      PollsetConsolidate(dc). It walks the current pollset and:
 *        - For connection entries: frees those that are fully shut down
 *          and have no live streams (quic_conn_can_be_freed_postloop).
 *        - For stream entries: optionally finalizes idle streams,
 *          drops R/W interest for closed halves, and reaps streams that
 *          are definitively dead (both halves FIN or RESET and queues empty).
 *
 *      To avoid invalidating the iteration state, objects selected for
 *      destruction are first collected into a small local array and are
 *      SSL_free()'d only after the scan completes. Pollset slots are
 *      punched out immediately via PollsetMarkDead(), and StreamCtx
 *      entries are unregistered once deemed dead.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      - Removes dead streams/connections from the pollset and connection
 *        list; updates dc->u.h3.first_dead for reuse.
 *      - May disable per-entry R/W interest based on observed close state.
 *      - Frees SSL* objects for dead streams/connections after the scan.
 *      - Produces diagnostic logs for each action (skip/postpone/kill).
 *
 *----------------------------------------------------------------------
 */
static void
PollsetSweep(NsTLSConfig *dc, size_t poll_result_count)
{
    size_t         i, nrItems = PollsetCount(dc);
    NsTLSH3Config *h3 = &dc->u.h3;

    if (poll_result_count > 0) {
        /*
         * Omit debug for timeouts
         */
        Ns_Log(Ns_LogQuicDebug, "[%lld] PollsetSweep begin npoll %ld", (long long)dc->iter, nrItems);
    }
    for (i = 0; i < nrItems; i++) {
        int        stype;
        SSL       *s = h3->ssl_items.data[i];
        ConnCtx   *cc;
        uint64_t   sid, mask;
        StreamCtx *sc;
        bool       finalized;

        if (s == NULL) {
            continue;
        }

        /* Resolve the owning connection context for this entry (conn or stream).
           Listener sockets won't have one  -  skip those automatically. */

        cc = SSL_get_ex_data(s, h3->cc_idx);
        if (cc == NULL) {
            /* listener or foreign object */
            continue;
        }

        /* 1) Connection object? Treat it as conn regardless of stream_type. */
        if (s == cc->h3ssl.conn) {
            if (quic_conn_can_be_freed_postloop(s, cc)) {
                Ns_Log(Ns_LogQuicDebug,
                       "[%lld] H3 PollsetSweep: kill conn %p",
                       (long long)dc->iter, (void *)s);

                PollsetReapConnection(dc, cc,"conn postloop reap");
            }
            continue;
        }

        /* 2) Non-stream objects (e.g., listener) */
        stype = SSL_get_stream_type(s);
        if (stype == SSL_STREAM_TYPE_NONE) {
            continue;
        }

        /* 3) Streams without a usable id yet - postpone */
        sid = SSL_get_stream_id(s);
        if (sid == (uint64_t)-1) {  /* UINT64_MAX */
            Ns_Log(Ns_LogQuicDebug, "[%lld] H3 PollsetSweep: postpone unknown stream %p type %d %s",
                   (long long)dc->iter, (void*)s, stype, ossl_quic_stream_type_str(stype));
            continue;
        }

        /* From here on we have only streams with valid sids */
        sc = SSL_get_ex_data(s, h3->sc_idx);

        if (sc == NULL) {
            Ns_Log(Ns_LogQuicDebug, "[%lld] H3 PollsetSweep: stream %p sid %llu not registered yet; skip",
                   (long long)dc->iter, (void*)s, (long long)sid);
            continue;
        }

        if (!StreamCtxIsServerUni(sc)) {
            finalized = h3_stream_maybe_finalize(sc, "PollsetSweep");
            if (!finalized && !sc->seen_io && !H3_TX_CLOSED(sc) && !H3_RX_CLOSED(sc)) {
                /* We've already disabled W inside maybe_finalize if idle. */
                Ns_Log(Ns_LogQuicDebug, "[%lld] H3 PollsetSweep: stream %p sid %llu already disabled W; skip",
                       (long long)dc->iter, (void*)s, (long long)sid);
                continue;
            }
        }

        /* Still keep the "don't free without IO" rule for freeing. */
        if (!sc->seen_io && !H3_TX_CLOSED(sc) && !H3_RX_CLOSED(sc)) {
            /* We've already disabled EW above if nothing to write. */
            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] H3 PollsetSweep: don't sweep stream without io %p kind %s",
                   (long long)dc->iter,
                   (void *)s,
                   H3StreamKind_str(sc->kind));
            continue;
        }

        if (StreamCtxDeliveryRefs(sc) > 0u) {
            continue;
        }

        /* Adjust poll interest for closed sides */
        mask = PollsetGetEvents(dc, s, sc);

        {
            const uint32_t io_state = H3_IO_STATE(sc);
            const bool rx_closed    = (io_state & (H3_IO_RX_FIN | H3_IO_RESET)) != 0u;
            const bool tx_closed    = (io_state & (H3_IO_TX_FIN | H3_IO_RESET)) != 0u;
            const bool reset        = (io_state & H3_IO_RESET) != 0u;
            const bool both_closed  = (io_state & (H3_IO_RX_FIN | H3_IO_TX_FIN)) == (H3_IO_RX_FIN | H3_IO_TX_FIN);
            const bool rx_empty      = sc->rx_len == sc->rx_off;

            /*
             * If peer finished our read side (or stream was reset), and we
             * have no unread app bytes left, drop R interest.
             */
            if (rx_closed
                && (mask & SSL_POLL_EVENT_R) != 0u
                && rx_empty) {
                PollsetDisableRead(dc, s, sc,
                                   "PollsetSweep: no unread data");
                mask &= ~SSL_POLL_EVENT_R;
            }
            /*
             * If we concluded the write side, or the stream was reset, drop
             * write interest for server-initiated unidirectional streams.
             */
            if (StreamCtxIsServerUni(sc)
                && tx_closed
                && (mask & SSL_POLL_EVENT_W) != 0u) {
                PollsetDisableWrite(dc, s, sc,
                                    "PollsetSweep: tx closed");
                mask &= ~SSL_POLL_EVENT_W;
            }

            /*
             * A reset stream cannot deliver remaining output. For normal
             * completion, reap only after both sides have closed and all
             * transmit data has drained.
             */
            if (rx_empty && reset) {
                Ns_Log(Ns_LogQuicDebug,
                       "[%lld] H3 PollsetSweep: kill reset stream %p"
                       " kind %s",
                       (long long)dc->iter,
                       (void *)s,
                       H3StreamKind_str(sc->kind));

                PollsetMarkDead(cc, s, "sweep: reset stream dead");
                StreamCtxUnregister(sc);

            } else if (rx_empty && both_closed) {
                SharedTxStatus status = SharedTxStatusRead(&sc->sh);

                if (SharedTxStatusIsEmpty(&status)) {
                    Ns_Log(Ns_LogQuicDebug,
                           "[%lld] H3 PollsetSweep: kill stream %p"
                           " kind %s rx_empty %d queued %d"
                           " pending %zu reset %d",
                           (long long)dc->iter,
                           (void *)s,
                           H3StreamKind_str(sc->kind),
                           rx_empty,
                           status.queued,
                           status.pending_bytes,
                           reset);

                    PollsetMarkDead(cc, s,
                                    "sweep: stream definitely dead");
                    StreamCtxUnregister(sc);
                }
            }
        }
    }

    PollsetFreeDeadItems(dc);

    if (poll_result_count > 0) {
        /*
         * Omit debug for timeouts
         */
        Ns_Log(Ns_LogQuicDebug, "[%lld] PollsetSweep DONE"
               " ssl %zu"
               " mutex %zu"
               " shared_mutex %zu"
               " dead %zu"
               " conns %zu",
               (long long)dc->iter,
               h3->ssl_items.size,
               h3->mutex_items.size,
               h3->shared_mutex_items.size,
               h3->dead_items.size,
               h3->conns.size
               );
    }
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetFreeDeadItems --
 *
 *      Free detached stream SSL objects before freeing their parent
 *      connections. Leave streams with outstanding delivery references
 *      and their parent connections on the deferred cleanup list.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Releases eligible stream and connection resources and compacts
 *      the deferred cleanup list.
 *
 *----------------------------------------------------------------------
 */
static void
PollsetFreeDeadItems(NsTLSConfig *dc)
{
    NsTLSH3Config *h3 = &dc->u.h3;
    size_t         i;

    /* Now it's safe to actually free the SSL objects. */
    /*
     * Free eligible stream SSL objects first.
     */
    for (i = 0u; i < h3->dead_items.size; i++) {
        SSL *ssl = h3->dead_items.data[i];

        if (ssl != NULL) {
            StreamCtx *sc = SSL_get_ex_data(ssl, h3->sc_idx);

            if (sc == NULL) {
                continue;
            }

            if (StreamCtxDeliveryRefs(sc) > 0u) {
                continue;
            }

#ifdef QUIC_MEM_STATS
            QuicMemStatsIncr(&quicMemStats.counters.ssl_stream_free_call);
            QuicMemStatsStreamFreeCall(sc);
#endif
            StreamCtxUnregister(sc);
            h3->dead_items.data[i] = NULL;
            SSL_free(ssl);
        }
    }

    /*
     * Free connection and other non-stream SSL objects second.
     */
    for (i = 0u; i < h3->dead_items.size; i++) {
        SSL *ssl = h3->dead_items.data[i];

        if (ssl != NULL) {
            StreamCtx *sc = SSL_get_ex_data(ssl, h3->sc_idx);

            if (sc != NULL) {
                /*
                 * This is a delivery-owned stream retained for a later sweep.
                 */
                continue;

            } else {
                ConnCtx *cc = SSL_get_ex_data(ssl, h3->cc_idx);

                if (cc != NULL && ssl == cc->h3ssl.conn) {
                    if (PollsetHasDeferredStreamForConn(dc, cc)) {
                        continue;
                    }
                    ConnCtxFreeH3(cc);
                    QuicMemStatsIncr(&quicMemStats.counters.ssl_conn_free_call);
                } else {
                    QuicMemStatsIncr(&quicMemStats.counters.ssl_other_free_call);
                }
            }

            h3->dead_items.data[i] = NULL;
            SSL_free(ssl);
        }
    }

    /*
     * Compact dead_items, retaining only SSL objects whose cleanup is still
     * deferred.
     */
    if (h3->dead_items.size > 0) {
        size_t readIdx;
        size_t writeIdx = 0u;
        size_t oldLength = h3->dead_items.size;

        for (readIdx = 0u;
             readIdx < h3->dead_items.size;
             readIdx++) {
            void *item = h3->dead_items.data[readIdx];

            if (item != NULL) {
                h3->dead_items.data[writeIdx++] = item;
            }
        }

        Ns_DListSetLength(&h3->dead_items, writeIdx);
        Ns_Log(Ns_LogQuicDebug, "[%lld] PollsetSweep compacted dead items from %zu to %zu", (long long)dc->iter, oldLength, writeIdx);

        if (writeIdx > 0
            && Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
            for (size_t i = 0u; i < writeIdx; i++) {
                SSL       *ssl = h3->dead_items.data[i];
                StreamCtx *sc  = SSL_get_ex_data(ssl, h3->sc_idx);

                if (sc != NULL) {
                    const unsigned int deliveryRefs = StreamCtxDeliveryRefs(sc);

                    Ns_Log(Ns_LogQuicDebug,
                           "[%lld] PollsetSweep: retain detached stream SSL %p "
                           "sc %p deliveryRefs %u",
                           (long long)dc->iter,
                           (void *)ssl,
                           (void *)sc,
                           deliveryRefs);
                } else {
                    ConnCtx *cc = SSL_get_ex_data(ssl, h3->cc_idx);

                    Ns_Log(Ns_LogQuicDebug,
                           "[%lld] PollsetSweep: retain detached connection SSL %p "
                           "cc %p",
                           (long long)dc->iter,
                           (void *)ssl,
                           (void *)cc);
                }
            }
        }
    }
}

/*
 *----------------------------------------------------------------------
 *
 * PollsetConsolidate --
 *
 *      Compact the active SSL pollset after entries have been detached
 *      with PollsetMarkDead().
 *
 *      PollsetMarkDead() leaves inactive slots in ssl_items and records
 *      the lowest such index in first_dead. This function fills these
 *      holes by moving active entries from the logical end of the
 *      pollset. The SSL pointer, poll item, and associated mutex pointers
 *      are moved together, and the cached pollset index in the moved
 *      connection or stream context is updated.
 *
 *      Detached SSL objects are kept independently in dead_items and are
 *      therefore not involved in compaction.
 *
 *      On return, the active range [0, PollsetCount(dc)) is dense,
 *      npoll identifies its last valid index, and first_dead is reset.
 *      The allocated DList storage is retained as high-water storage for
 *      subsequent reuse.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Reorders active pollset entries, updates cached pollset indices,
 *      decreases npoll, and resets first_dead.
 *
 *----------------------------------------------------------------------
 */
static void
PollsetConsolidate(NsTLSConfig *dc)
{
    NsTLSH3Config *h3 = &dc->u.h3;

    if (h3->first_dead > 0u) {
        size_t i    = h3->first_dead;
        size_t last = h3->npoll;

        while (i <= last) {
            if (h3->ssl_items.data[i] == NULL) {
                /*
                 * Found a hole at position i. Move the current last entry
                 * into the hole. When the last entry is itself inactive,
                 * simply shrink the logical end and inspect i again.
                 */
                if (i != last) {
                    SSL       *ssl              = h3->ssl_items.data[last];
                    Ns_Mutex   holeMutex        = (Ns_Mutex)h3->mutex_items.data[i];
                    Ns_Mutex   movedMutex       = (Ns_Mutex)h3->mutex_items.data[last];
                    Ns_Mutex   holeSharedMutex  = (Ns_Mutex)h3->shared_mutex_items.data[i];
                    Ns_Mutex   movedSharedMutex = (Ns_Mutex)h3->shared_mutex_items.data[last];
                    /*
                     * Move the last active-pollset entry into the hole.
                     * The mutex objects belonging to the destination hole
                     * are moved to the old tail slot for later reuse.
                     */
                    h3->ssl_items.data[i] = ssl;
                    h3->poll_items[i] = h3->poll_items[last];

                    h3->mutex_items.data[i] = movedMutex;
                    h3->mutex_items.data[last] = holeMutex;

                    h3->shared_mutex_items.data[i] = movedSharedMutex;
                    h3->shared_mutex_items.data[last] = holeSharedMutex;

                    if (ssl != NULL) {
                        ConnCtx   *cc = SSL_get_ex_data(ssl, h3->cc_idx);
                        StreamCtx *sc = SSL_get_ex_data(ssl, h3->sc_idx);

                        if (sc != NULL) {
                            /*
                             * We moved a stream.
                             */
                            sc->pidx = i;

                            assert(sc->lock == (Ns_Mutex)h3->mutex_items.data[i]);
                            assert(sc->sh.lock == (Ns_Mutex)h3->shared_mutex_items.data[i]);

                        } else if (cc != NULL
                                   && ssl == cc->h3ssl.conn) {
                            /*
                             * We moved a connection.
                             */
                            cc->pidx = i;

                            assert(cc->shared.lock == (Ns_Mutex)h3->shared_mutex_items.data[i]);

                        } else {
                            Ns_Log(Ns_LogQuicDebug,
                                   "[%lld] Consolidate: moved slot %zu "
                                   "into hole %zu, but no index was "
                                   "updated for %p",
                                   (long long)dc->iter,
                                   last, i, (void *)ssl);
                        }

                        Ns_Log(Ns_LogQuicDebug,
                               "[%lld] Consolidate: moved slot %zu "
                               "into hole %zu",
                               (long long)dc->iter, last, i);
                    }
                }

                /*
                 * Clear the old tail slot. Its mutex objects remain in the
                 * parallel lists and are available for reuse by PollsetAdd().
                 */
                h3->ssl_items.data[last] = NULL;
                memset(&h3->poll_items[last], 0, sizeof(h3->poll_items[last]));

                last--;
                h3->npoll--;

                /*
                 * Do not increment i here. If the old tail was inactive,
                 * position i is still a hole and must be inspected again.
                 */

            } else {
                i++;
            }
        }

        h3->first_dead = 0u;
        PollsetPrint(dc, "after consolidate", NS_TRUE);
    }
}


/*======================================================================
 * Function Implementations:  NaviServer Interface
 *======================================================================
 */

/*
 *----------------------------------------------------------------------
 *
 * NsTimeToTimeval --
 *
 *      Convert an Ns_Time structure (NaviServer's internal time type)
 *      into a POSIX-compatible struct timeval for use with system calls
 *      such as select(), poll(), or gettimeofday()-style APIs.
 *
 *      Handles platform-specific differences between Windows and POSIX:
 *        - On Windows, timeval fields are of type long.
 *        - On POSIX systems, tv_usec is typically suseconds_t.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Writes the converted seconds and microseconds into *dst.
 *      On 32-bit Windows, seconds may truncate beyond the year 2038.
 *
 *----------------------------------------------------------------------
 */
static void NsTimeToTimeval(const Ns_Time *src, struct timeval *dst)
{
    time_t sec  = src->sec;
    long   usec = src->usec;

#if defined(_WIN32)
    /* Windows: struct timeval.tv_usec is long */
    dst->tv_sec  = (long)sec;   /* beware: truncates beyond 2038 */
    dst->tv_usec = (long)usec;
#else
    /* POSIX: struct timeval.tv_usec is suseconds_t */
    dst->tv_sec  = (time_t)sec;
    dst->tv_usec = (suseconds_t)usec;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * SockEnsureReqHeaders --
 *
 *      Ensure that the given HTTP/3 stream has an initialized Ns_Set
 *      for its request headers. This helper wraps NsSockEnsureRequest()
 *      to guarantee that the associated Sock and Request structures
 *      exist and are properly set up before returning the header set.
 *
 * Results:
 *      Returns a pointer to the Ns_Set containing the request headers.
 *
 * Side effects:
 *      May allocate and initialize a Request structure if it does not
 *      already exist for the given StreamCtx's associated Ns_Sock.
 *
 *----------------------------------------------------------------------
 */
static inline Ns_Set *
SockEnsureReqHeaders(StreamCtx *sc)
{
    return NsSockEnsureRequest((Sock *)sc->nsSock)->headers;
}

/*
 *----------------------------------------------------------------------
 *
 * SockDispatchFinishedRequest --
 *
 *      Prepare a completed HTTP/3 request body and attempt to dispatch
 *      the request through the standard NaviServer connection-pool
 *      machinery.
 *
 *      Before calling NsDispatchRequest(), this function claims dispatch
 *      for the stream to prevent concurrent or repeated dispatch. For an
 *      in-memory request body, it appends the terminating NUL and sets the
 *      request content pointers once. File-backed request bodies require
 *      no additional preparation here.
 *
 *      When NsDispatchRequest() returns NS_TIMEOUT, queue ownership was
 *      not transferred. The dispatch claim is therefore cleared so
 *      h3_conn_dispatch_ready_requests() can retry the request later.
 *
 *      When NsDispatchRequest() returns NS_ERROR, a terminal response,
 *      such as a 503 response for a queue overrun, has already been
 *      staged. The dispatch claim is retained, the socket is closed
 *      through the driver, and the result is normalized to NS_OK.
 *
 * Results:
 *      NS_TIMEOUT when the request remains deferred for a later dispatch
 *      attempt. NS_OK when ownership was transferred successfully, a
 *      terminal response was staged, or the socket was already detached.
 *
 * Side effects:
 *      May finalize the in-memory request body, modify the stream's
 *      H3_IO_REQ_DISPATCHED state, transfer socket ownership to a
 *      connection queue, or initiate completion of a terminal response.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
SockDispatchFinishedRequest(StreamCtx *sc)
{
    Ns_ReturnCode result = NS_OK;
    Sock          *sockPtr = (Sock *)sc->nsSock;

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3[%lld] SockDispatchFinishedRequest %.2x",
           (long long)sc->cc->dc->iter, (long long)sc->quic_sid, StreamCtxIoState(sc));


    /*
     * A NULL socket means that the stream has already been handed off
     * or otherwise completed and detached.
     */
    if (sockPtr != NULL && StreamCtxClaimDispatch(sc)) {
        Request *reqPtr = sockPtr->reqPtr;

        /*
         * Prepare the completed request body. Guard the in-memory case so a
         * later NS_TIMEOUT retry does not append another trailing NUL.
         */
        if (sockPtr->tfd != NS_INVALID_FD) {
            assert(reqPtr->content == NULL);

        } else if (reqPtr->content == NULL) {
            /*
             * Finalize the in-memory request body once. A dispatch retry after
             * NS_TIMEOUT must not append another trailing NUL.
             */
            Tcl_DStringAppend(&reqPtr->buffer, "", 1);
            reqPtr->content = reqPtr->buffer.string;
            reqPtr->next = reqPtr->content;
        }

        result = NsDispatchRequest(sockPtr);
        if (result != NS_TIMEOUT) {
            sc->cc->preserve_response = NS_TRUE;
        }

        if (result == NS_TIMEOUT) {
            /*
             * Ownership was not transferred. Undo the provisional
             * dispatch claim so PollsetSweep() can retry.
             */
            H3_IO_CLEAR(sc, H3_IO_REQ_DISPATCHED);

            Ns_Log(Ns_LogQuicDebug,
                   "H3[%lld] SockDispatchFinishedRequest NS_TIMEOUT:"
                   " state %.2x sock %p",
                   (long long)sc->quic_sid,
                   StreamCtxIoState(sc),
                   (void *)sc->nsSock);

        } else if (result == NS_ERROR) {
            /*
             * The claim remains set. A terminal response was staged.
             */
            Close((Ns_Sock *)sockPtr);
            result = NS_OK;

        }

        /*
         * On NS_OK, retain H3_IO_REQ_DISPATCHED: ownership was
         * transferred successfully.
         */
    }

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_ModuleInit --
 *
 *      Module initialization callback for the "quic" (QUIC) driver.
 *      Registers the UDP/QUIC transport in NaviServer, sets up its
 *      driver callbacks, and creates an OpenSSL TLS context using
 *      the QUIC-specific method (OSSL_QUIC_server_method).
 *
 * Parameters:
 *      server   - Name/path of the current server (may be NULL when
 *                 loaded globally).
 *      module   - The module name
 *
 * Returns:
 *      NS_OK    if the driver and its SSL context were initialized
 *               successfully.
 *      NS_ERROR on any failure (configuration lookup, driver registration,
 *               TLS context creation, or ex_data index allocation).
 *
 * Side Effects:
 *      Allocates an NsTLSConfig, registers the driver with Ns_DriverInit(),
 *      creates an SSL_CTX (via Ns_TLS_CtxServerInit), and allocates an SSL
 *      ex_data index for per-connection storage.
 *
 *----------------------------------------------------------------------
 */
NS_EXPORT Ns_ReturnCode Ns_ModuleInit(const char *server, const char *module)
{
    Ns_ReturnCode     result = NS_OK;
    const char       *section, *httpsSection;
    NsTLSConfig      *dc;
    Ns_DriverInitData init;
    Ns_Time           timeout;
    Ns_ConfigView     configView;

    memset(&init, 0, sizeof(init));
    Ns_LogQuicDebug = Ns_CreateLogSeverity("Debug(quic)");

    section = Ns_ConfigGetPath(server, module, (char *)0);
    httpsSection = Ns_ConfigString(section, "https", "ns/module/https");
    configView.primary = section;
    configView.fallback = httpsSection;

    if (Ns_ConfigGetSection2(httpsSection, NS_FALSE) == NULL) {
        Ns_Log(Error, "quic: linkage to httpsSection <%s> failed", httpsSection);
        return NS_ERROR;
    }
    Ns_LogQuicDebug = Ns_CreateLogSeverity("Debug(quic)");

    Ns_MutexInit(&quicDriverInitLock);
    Ns_MutexSetName(&quicDriverInitLock, "quic:global");

    /*
     * Load parameters from the specified section
     */

    Ns_LogSeveritySetEnabled(Ns_LogQuicDebug, Ns_ConfigBool(section, "debug", NS_FALSE));

    dc = NsTLSConfigNewView(&configView);
    Ns_Log(Ns_LogQuicDebug, "Ns_ModuleInit <%s> <%s> has dc %p", server, module, (void*)dc);

    Ns_AtomicUint32Init(&dc->u.h3.waker_pending, 0u);

    dc->u.h3.npoll          = (size_t)-1;   /* so first PollsetAdd lands at index 0 */
    dc->u.h3.nr_listeners   = 0;
    dc->u.h3.progress_epoch = 0u;

    PollsetInit(dc);
    dc->u.h3.settings.validate_client_address = Ns_ConfigBool(section, "validateclientaddress", NS_TRUE);
    if (!dc->u.h3.settings.validate_client_address) {
        Ns_Log(Notice,
               "H3: QUIC client address validation disabled; "
               "address-validation Retry packets will not be sent");
    }
    dc->u.h3.settings.recvbufsize = (size_t)Ns_ConfigMemUnitRange(section, "recvbufsize", "8MB",
                                                                  8 * 1024 * 1024, 0, INT_MAX);
    dc->u.h3.settings.sendbufsize = (size_t)Ns_ConfigMemUnitRange(section, "sendbufsize", "8MB",
                                                                  8 * 1024 * 1024, 0, INT_MAX);
    dc->u.h3.settings.sendqueuesize =
        (size_t)Ns_ConfigMemUnitRange(section, "sendqueuesize", "256kB",
                                      256 * 1024, 1024, INT_MAX);
    dc->u.h3.settings.max_udp_payload_size = (size_t)Ns_ConfigMemUnitRange(section, "maxudppayloadsize", "1200",
                                                                  1200, 1200, 65527);
    Ns_Log(Ns_LogQuicDebug, "H3: configured maximum UDP receive payload: %zu", dc->u.h3.settings.max_udp_payload_size);
#if !defined(HAVE_OPENSSL_4_1)
    if (dc->u.h3.settings.max_udp_payload_size != 1200u) {
        Ns_Log(Warning, "parameter 'maxudppayloadsize' requires OpenSSL 4.1 or newer");
    }
#endif

    Ns_ConfigTimeUnitRange(section, "idletimeout",
                           "3s", 0, 0, LONG_MAX, 0,
                           &timeout);
    NsTimeToTimeval(&timeout, &dc->u.h3.settings.idle_timeout);
    Ns_ConfigTimeUnitRange(section, "draintimeout",
                           "10ms", 0, 0, LONG_MAX, 0,
                           &timeout);
    NsTimeToTimeval(&timeout, &dc->u.h3.settings.drain_timeout);

#ifdef QUIC_MEM_STATS
    Ns_MutexInit(&quicMemStats.lock);
    Ns_MutexSetName2(&quicMemStats.lock, "h3", "memstats");
#endif

    init.version = NS_DRIVER_VERSION_8;
    init.name = "quic";
    init.listenProc = Listen;
    init.acceptProc = Accept;
    init.recvProc = Recv;
    init.requestProc = NULL;
    init.sendProc = Send;
    init.sendFileProc = NULL;
    init.sendReadyProc = SendReady;
    init.sendCancelProc = SendCancel;
    init.sendWaitProc = SendWait;
    init.keepProc = Keep;
    init.connInfoProc = ConnInfo;
    init.clientcertInfoProc = ClientcertInfo;
    init.closeProc = Close;
    init.opts = NS_DRIVER_UDP | NS_DRIVER_QUIC;
    init.arg = dc;
    init.path = section;
    init.fallbackPath = httpsSection;
    init.protocol = "https";
    init.defaultPort = 443;
    init.libraryVersion = OPENSSL_VERSION_TEXT;
    init.driverThreadProc  = QuicThread;
    init.headersEncodeProc = h3_stream_build_resp_headers;

    // TODO: should we handle vhostcertificates?


    if (Ns_DriverInit(server, module, &init) != NS_OK) {
        Ns_Log(Error, "quic: driver init failed.");
        ns_free(dc);
        result = NS_ERROR;

    } else {
        /*
         * Create an SSL_CTX the same way as for HTTP/1.*, but by passing NS_DRIVER_UDP,
         * we are using
         *
         *     server_method = OSSL_QUIC_server_method();
         *     ctx = SSL_CTX_new(server_method);
         *
         * instead of TLS_server_method().
         */
        static char conn_ctx_tag[] = "ConnCtx";
        static char stream_ctx_tag[] = "StreamCtx";
        int rc = Ns_TLS_CtxServerInitView(&configView, NULL, NS_DRIVER_QUIC|NS_DRIVER_SNI,
                                          dc, &dc->ctx);
        Ns_Log(Ns_LogQuicDebug, "quic: created sslCtx %p for dc %p",
               (void*)dc->ctx, (void*)dc);

        if (rc != TCL_OK) {
            Ns_Log(Error, "nsssl: could not initialize OpenSSL context for QUIC (section %s): %s",
                   section, strerror(errno));
            result = NS_ERROR;
        } else {
            uint64_t domain_flags = (uint64_t)-1;

            SSL_CTX_get_domain_flags(dc->ctx, &domain_flags);
            Ns_Log(Ns_LogQuicDebug, "quic: created sslCtx %p, num tickets %ld domain_flags %02" PRIx64,
                   (void*)dc->ctx, SSL_CTX_get_num_tickets(dc->ctx), domain_flags);

            if (SSL_CTX_set_domain_flags(dc->ctx, SSL_DOMAIN_FLAG_THREAD_ASSISTED) != 1) {
                Ns_Log(Error, "QUIC: SSL_CTX_set_domain_flags(THREAD_ASSISTED) failed");
            }

            /*
             * Keep as default a no explicit settings config. This means NST +
             * resumption ON, 0-RTT OFF.
             *
             * Working config = NSTs + resumption, no 0-RTT.
             */
            //SSL_CTX_set_num_tickets(dc->ctx, 2);              // default in OpenSSL
            //SSL_CTX_set_max_early_data(dc->ctx, 0);           // don't advertise 0-RTT

            /*
             * The following deactivates stateless session tickets.
             */
            //SSL_CTX_set_options(dc->ctx, SSL_OP_NO_TICKET);

            // FF can balk at hybrid KEM groups in QUIC
            //SSL_CTX_set1_groups_list(dc->ctx, "X25519:P-256");

        }
        dc->u.h3.cc_idx = SSL_get_ex_new_index(0, conn_ctx_tag, NULL, NULL, ossl_cc_exdata_free);
        dc->u.h3.sc_idx = SSL_get_ex_new_index(0, stream_ctx_tag, NULL, NULL, ossl_sc_exdata_free);

        Ns_Log(Ns_LogQuicDebug, "H3 set ex_data indices cc_idx %d sc_idx %d", dc->u.h3.cc_idx, dc->u.h3.sc_idx);

        if (result == NS_OK && (dc->u.h3.cc_idx < 0 || dc->u.h3.sc_idx < 0)) {
            Ns_Log(Error, "quic: Could not allocate SSL ex_data index");
            result = NS_ERROR;
        }
    }

    if (result != NS_ERROR) {
        Ns_Log(Notice, "quic: driver loaded");
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * QuicLogNoProgress --
 *
 *      Log a bounded diagnostic snapshot when the HTTP/3 poll loop has
 *      completed many consecutive ready iterations without progress
 *      recorded at the selected QuicNoteProgress() instrumentation
 *      points.
 *
 *      This is a best-effort diagnostic heuristic, not a protocol
 *      invariant. OpenSSL or nghttp3 may have made internal progress at
 *      a location that is not instrumented. A report therefore means
 *      "no tracked progress", rather than proving that no state changed.
 *
 * Arguments:
 *      dc           - HTTP/3 driver configuration containing the pollset.
 *      numitems     - Number of valid entries considered by SSL_poll().
 *      poll_result_count - Number of ready entries reported by SSL_poll().
 *      iterations   - Consecutive iterations without observed progress.
 *      timeoutPtr   - Timeout used for the current SSL_poll() call.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Writes a bounded diagnostic snapshot to the server log. It does
 *      not modify poll interests, connection state, stream state, or the
 *      contents of the pollset.
 *
 *----------------------------------------------------------------------
 */
static void
QuicLogNoProgress(NsTLSConfig *dc, size_t numitems,
                  size_t poll_result_count, uint64_t iterations,
                  const struct timeval *timeoutPtr)
{
    size_t         shown = 0u, ready = 0u;
    size_t         i;
    NsTLSH3Config *h3 = &dc->u.h3;

    Ns_Log(Warning,
           "[%lld] H3 poll loop recorded no tracked progress for %llu iterations: "
           "poll_result_count %zu, items %zu, timeout %ld.%06ld",
           (long long)dc->iter,
           (unsigned long long)iterations,
           poll_result_count, numitems,
           (long)timeoutPtr->tv_sec,
           (long)timeoutPtr->tv_usec);



    for (i = 0u; i < numitems; i++) {
        SSL_POLL_ITEM *item = &h3->poll_items[i];
        SSL           *ssl  = h3->ssl_items.data[i];
        StreamCtx     *sc;

        if (item->revents == SSL_POLL_EVENT_NONE) {
            continue;
        }

        ready++;

        if (shown >= H3_NO_PROGRESS_DUMP_MAX) {
            continue;
        }

        sc = ssl != NULL
            ? SSL_get_ex_data(ssl, h3->sc_idx)
            : NULL;

        if (sc != NULL) {
            Ns_Log(Warning,
                   "[%lld] H3 stalled item %zu: SSL %p H3[%lld] kind %s"
                   " events 0x%08" PRIx64 " revents 0x%08" PRIx64
                   " io_state 0x%02x rx %zu/%zu fin_pending %d"
                   " eof_seen %d wants_write %d",
                   (long long)dc->iter,
                   i, (void *)ssl,
                   (long long)sc->quic_sid,
                   H3StreamKind_str(sc->kind),
                   item->events, item->revents,
                   StreamCtxIoState(sc),
                   sc->rx_off, sc->rx_len,
                   sc->rx_fin_pending,
                   sc->eof_seen,
                   sc->wants_write);

            {
                uint64_t size = 0u, used = 0u, avail = 0u;
                SharedTxStatus status;

                (void)SSL_get_stream_write_buf_size(ssl, &size);
                (void)SSL_get_stream_write_buf_used(ssl, &used);
                (void)SSL_get_stream_write_buf_avail(ssl, &avail);

                Ns_Log(Warning,
                       "[%lld] H3[%lld] last write WANT:"
                       " remaining %zu, count %" PRIu64 ","
                       " write buffer size %" PRIu64
                       " used %" PRIu64 " available %" PRIu64,
                       (long long)dc->iter,
                       (long long)sc->quic_sid,
                       sc->write_want_remaining,
                       sc->write_want_count,
                       size, used, avail);
                status = SharedTxStatusRead(&sc->sh);

                Ns_Log(Warning,
                       "[%lld] H3[%lld] shared TX:"
                       " queued %d pending %zu closed_by_app %d"
                       " buffered %zu resume_enqueued %u",
                       (long long)dc->iter,
                       (long long)sc->quic_sid,
                       status.queued,
                       status.pending_bytes,
                       status.closed_by_app,
                       SharedBufferedBytes(&sc->sh),
                       Ns_AtomicUint32LoadRelaxed(&sc->sh.resume_enqueued));
            }

        } else {
            ConnCtx *cc = ssl != NULL
                ? SSL_get_ex_data(ssl, h3->cc_idx)
                : NULL;

            Ns_Log(Warning,
                   "[%lld] H3 stalled item %zu: SSL %p type %s"
                   " init_finished %d events 0x%08" PRIx64
                   " revents 0x%08" PRIx64
                   " handshake_done %d wants_write %d resume_pending %d"
                   " conn_closed %d connection_state %d"
                   " server_streams c/p/r %d/%d/%d",
                   (long long)dc->iter,
                   i, (void *)ssl,
                   cc == NULL ? "listener" : "connection",
                   cc != NULL ? SSL_is_init_finished(ssl) : -1,
                   item->events, item->revents,
                   cc != NULL ? cc->handshake_done : -1,
                   cc != NULL ? cc->wants_write : 0,
                   cc != NULL ? SharedHasResumePending(&cc->shared) : 0,
                   cc != NULL ? cc->conn_closed : -1,
                   cc != NULL ? cc->connection_state : -1,
                   cc != NULL ? cc->h3ssl.cstream != NULL : -1,
                   cc != NULL ? cc->h3ssl.pstream != NULL : -1,
                   cc != NULL ? cc->h3ssl.rstream != NULL : -1);

        }
        shown++;
    }

    if (ready > shown) {
        Ns_Log(Warning,
               "[%lld] H3 no-progress report omitted %zu additional "
               "ready poll items",
               (long long)dc->iter, ready - shown);
    }
}


#define H3_IDLE_DUMP_MAX 16u

/*
 *----------------------------------------------------------------------
 *
 * QuicLogIdlePollset --
 *
 *      Log the state of HTTP/3 request streams which remain registered
 *      after SSL_poll() completed without reporting a ready item.
 *
 *      This diagnostic is intended to identify quiet stalls: active
 *      streams remain in the pollset, but no readiness event causes the
 *      driver to advance them. It reports aggregate state counters and a
 *      bounded sample of request streams, including their poll interests,
 *      transport state, queued output, application-close state, and socket
 *      delivery references.
 *
 *      The caller invokes this function only when Debug(h3) logging is
 *      enabled. Output is limited to H3_IDLE_DUMP_MAX stream entries.
 *
 * Arguments:
 *      dc       - HTTP/3 driver configuration containing the pollset.
 *      numitems - Number of valid pollset entries.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Writes diagnostic messages to the server log. No connection,
 *      stream, poll-interest, or queue state is modified.
 *
 *----------------------------------------------------------------------
 */
static void
QuicLogIdlePollset(NsTLSConfig *dc, size_t numitems)
{
    size_t bidi                 = 0u;
    size_t w_armed              = 0u;
    size_t wants_write          = 0u;
    size_t queued               = 0u;
    size_t pending              = 0u;
    size_t closed_by_app        = 0u;
    size_t with_delivery_refs   = 0u;
    size_t rx_fin               = 0u;
    size_t tx_fin               = 0u;
    size_t reset                = 0u;
    size_t eof_seen             = 0u;
    size_t shown                = 0u;
    size_t i;
    NsTLSH3Config *h3 = &dc->u.h3;

    /*
     * First produce aggregate counters. These are more useful than a
     * potentially arbitrary bounded sample when many streams are stranded.
     */
    for (i = 0u; i < numitems; i++) {
        SSL_POLL_ITEM *item = &h3->poll_items[i];
        SSL           *ssl  = h3->ssl_items.data[i];
        StreamCtx     *sc;
        SharedTxStatus status;
        bool           stream_wants_write;
        unsigned int   delivery_refs;

        if (ssl == NULL) {
            continue;
        }

        sc = SSL_get_ex_data(ssl, h3->sc_idx);
        if (sc == NULL || !StreamCtxIsBidi(sc)) {
            continue;
        }

        NS_TA_ASSERT_HELD(sc->cc, affinity);
        status = SharedTxStatusRead(&sc->sh);

        stream_wants_write = sc->wants_write;
        delivery_refs = StreamCtxDeliveryRefs(sc);

        bidi++;

        if ((item->events & SSL_POLL_EVENT_W) != 0u) {
            w_armed++;
        }
        if (stream_wants_write) {
            wants_write++;
        }
        if (status.queued) {
            queued++;
        }
        if (status.pending_bytes > 0u) {
            pending++;
        }
        if (status.closed_by_app) {
            closed_by_app++;
        }
        if (delivery_refs > 0u) {
            with_delivery_refs++;
        }
        if (H3_IO_HAS(sc, H3_IO_RX_FIN)) {
            rx_fin++;
        }
        if (H3_IO_HAS(sc, H3_IO_TX_FIN)) {
            tx_fin++;
        }
        if (H3_IO_HAS(sc, H3_IO_RESET)) {
            reset++;
        }
        if (sc->eof_seen) {
            eof_seen++;
        }
    }

    if (bidi == 0u) {
        return;
    }

    Ns_Log(Ns_LogQuicDebug,
           "[%lld] H3 idle poll with %zu bidi streams:"
           " W %zu wants_write %zu queued %zu pending %zu"
           " app_closed %zu delivery_refs %zu"
           " rx_fin %zu tx_fin %zu reset %zu"
           " eof_seen %zu",
           (long long)dc->iter,
           bidi,
           w_armed, wants_write, queued, pending,
           closed_by_app, with_delivery_refs,
           rx_fin, tx_fin, reset,
           eof_seen);

    /*
     * Log the connection-level interpretation as well. There should normally
     * be only one connection in the controlled workload, but do not assume
     * that here.
     */
    for (i = 0u; i < numitems; i++) {
        SSL     *ssl = h3->ssl_items.data[i];
        ConnCtx *cc;

        if (ssl == NULL) {
            continue;
        }

        cc = SSL_get_ex_data(ssl, h3->cc_idx);
        if (cc == NULL || ssl != cc->h3ssl.conn) {
            continue;
        }

        Ns_Log(Ns_LogQuicDebug,
               "[%lld] H3 idle connection SSL %p:"
               " handshake_done %d conn_closed %d"
               " wants_write %d resume_pending %d"
               " pending_work %d",
               (long long)dc->iter,
               (void *)ssl,
               cc->handshake_done,
               cc->conn_closed,
               cc->wants_write,
               SharedHasResumePending(&cc->shared),
               h3_conn_has_pending_work(cc));
    }

    /*
     * Add a bounded per-stream sample. Unlike QuicLogNoProgress(), this
     * deliberately includes items with revents == SSL_POLL_EVENT_NONE.
     */
    for (i = 0u; i < numitems && shown < H3_IDLE_DUMP_MAX; i++) {
        SSL_POLL_ITEM *item = &h3->poll_items[i];
        SSL           *ssl  = h3->ssl_items.data[i];
        StreamCtx     *sc;
        SharedTxStatus status;
        bool           stream_wants_write;
        unsigned int   delivery_refs;

        if (ssl == NULL) {
            continue;
        }

        sc = SSL_get_ex_data(ssl, h3->sc_idx);
        if (sc == NULL || !StreamCtxIsBidi(sc)) {
            continue;
        }

        NS_TA_ASSERT_HELD(sc->cc, affinity);
        status = SharedTxStatusRead(&sc->sh);

        stream_wants_write = sc->wants_write;
        delivery_refs = StreamCtxDeliveryRefs(sc);

        Ns_Log(Ns_LogQuicDebug,
               "[%lld] H3 idle item %zu: SSL %p H3[%lld]"
               " events 0x%08" PRIx64 " revents 0x%08" PRIx64
               " io_state 0x%02x wants_write %d"
               " queued %d pending %zu app_closed %d"
               " delivery_refs %u"
               " rx %zu/%zu fin_pending %d"
               " eof_seen %d"
               " hdrs_submitted %d"
               " stream_state r/w %d/%d"
               " shared headers ready %d",
               (long long)dc->iter,
               i, (void *)ssl, (long long)sc->quic_sid,
               item->events, item->revents,
               StreamCtxIoState(sc), stream_wants_write,
               status.queued,
               status.pending_bytes,
               status.closed_by_app,
               delivery_refs,
               sc->rx_off, sc->rx_len,
               sc->rx_fin_pending,
               sc->eof_seen,
               Ns_AtomicUint32LoadRelaxed(&sc->hdrs_submitted) != 0u,
               SSL_get_stream_read_state(ssl),
               SSL_get_stream_write_state(ssl),
               SharedHdrsIsReady(&sc->sh)
               );

        shown++;
    }

    if (bidi > shown) {
        Ns_Log(Ns_LogQuicDebug,
               "[%lld] H3 idle poll omitted %zu additional bidi streams",
               (long long)dc->iter, bidi - shown);
    }
}

#if defined(NS_QUIC_POLLSET_DIAGNOSTICS)
static void
PollsetValidate(const NsTLSConfig *dc, const char *where)
{
    NsTLSH3Config *h3;

    NS_NONNULL_ASSERT(dc != NULL);
    NS_NONNULL_ASSERT(where != NULL);
    *h3 = &dc->u.h3;

    if (h3->first_dead != 0u) {
        Ns_Log(Error,
               "[%lld] %s: first_dead %zu after consolidation, npoll %zu",
               (long long)dc->iter,
               where,
               h3->first_dead,
               h3->npoll);
        assert(h3->first_dead == 0u);
    }

    for (size_t i = h3->nr_listeners;
         i < PollsetCount(dc);
         i++) {
        if (h3->ssl_items.data[i] == NULL) {
            Ns_Log(Error,
                   "[%lld] %s: hole at slot %zu after consolidation, "
                   "npoll %zu",
                   (long long)dc->iter,
                   where,
                   i,
                   h3->npoll);
            assert(h3->ssl_items.data[i] != NULL);
        }
    }
}
#else
# define PollsetValidate(dc, where) ((void)0)
#endif


/*
 *----------------------------------------------------------------------
 *
 * TLSConfigClone --
 *
 *      Create a per-driver copy of the supplied TLS configuration.
 *      Immutable TLS configuration, including the SSL_CTX and its
 *      callback configuration, remains shared with the source. Mutable
 *      H3 runtime state is initialized independently for the new driver.
 *
 *      Configuration values and OpenSSL ex-data indices stored in
 *      source->u.h3 are preserved. Pollset storage, connection lists,
 *      wake state, counters and other thread-owned H3 state are not
 *      inherited from the source.
 *
 *      The source configuration must be fully initialized and must
 *      remain valid for the lifetime of the returned configuration.
 *      The caller must install the owning driver before using the clone
 *      to create listeners, connections or pollset entries.
 *
 * Results:
 *
 *      A newly allocated per-driver NsTLSConfig.
 *
 * Side effects:
 *
 *      Allocates memory and initializes the clone's H3 atomics, pollset
 *      containers and other runtime state. Does not modify the source
 *      configuration. The shared SSL_CTX reference is not duplicated.
 *
 *----------------------------------------------------------------------
 */
static NsTLSConfig *
TLSConfigClone(const NsTLSConfig *source)
{
    NsTLSConfig *dc = ns_malloc(sizeof(NsTLSConfig));

    memcpy(dc, source, sizeof(NsTLSConfig));
    memset(&dc->u.h3, 0, sizeof(dc->u.h3));

    /*
     * Do not inherit mutable QUIC runtime state. Preserve only the
     * configured values and globally allocated OpenSSL ex-data indices.
     */
    dc->u.h3.settings = source->u.h3.settings;
    dc->u.h3.cc_idx   = source->u.h3.cc_idx;
    dc->u.h3.sc_idx   = source->u.h3.sc_idx;

    Ns_AtomicUint32Init(&dc->u.h3.waker_pending, 0u);

    dc->u.h3.npoll          = (size_t)-1;
    dc->u.h3.nr_listeners   = 0u;
    dc->u.h3.progress_epoch = 0u;
    dc->u.h3.waker_fd       = NS_INVALID_SOCKET;

    PollsetInit(dc);

    return dc;
}

/*
 *----------------------------------------------------------------------
 *
 * QuicDriverStartDrain --
 *
 *      Begin draining the HTTP/3 driver. Stop accepting new connections,
 *      queue GOAWAY on established connections, and reject request
 *      streams that have not been dispatched. Keep the UDP listeners
 *      open so already dispatched requests can finish.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Changes listener poll interest, schedules GOAWAY frames for
 *      transmission, and resets and detaches undispatched request
 *      streams.
 *
 *----------------------------------------------------------------------
 */
static void
QuicDriverStartDrain(NsTLSConfig *dc)
{
    NsTLSH3Config *h3 = &dc->u.h3;
    size_t         i;

    for (i = 0u; i < h3->nr_listeners; i++) {
        h3->poll_items[i].events &= ~SSL_POLL_EVENT_IC;
    }

    for (i = 0u; i < h3->conns.size; i++) {
        ConnCtx *cc = h3->conns.data[i];

        if (cc->handshake_done && cc->h3conn != NULL) {
            /*
             * Send the final GOAWAY immediately. There is no admission
             * window between a shutdown notice and the final cutoff.
             */
            int rc = nghttp3_conn_shutdown(cc->h3conn);

            if (rc == 0) {
                cc->wants_write = NS_TRUE;
            } else {
                Ns_Log(Warning, "H3: could not queue GOAWAY: %s", nghttp3_strerror(rc));
            }
        }
    }

    /*
     * An incomplete upload or a request waiting to be dispatched is
     * not application work the server has committed to finish.
     * Detaching leaves a hole in the pollset; it does not move slots.
     */
    for (i = h3->nr_listeners; i < PollsetCount(dc); i++) {
        SSL *stream = h3->ssl_items.data[i];

        if (stream != NULL) {
            StreamCtx *sc = SSL_get_ex_data(stream, h3->sc_idx);

            if (sc != NULL && sc->kind == H3_KIND_BIDI_REQ
                && !H3_IO_HAS(sc, H3_IO_REQ_DISPATCHED)) {
                const SSL_STREAM_RESET_ARGS args = {
                    .quic_error_code = NGHTTP3_H3_REQUEST_REJECTED
                };

                if (!H3_IO_HAS(sc, H3_IO_RX_FIN | H3_IO_REQ_READY)) {
                    sc->cc->shutdown_rejected_incomplete = NS_TRUE;
                }
                (void)SSL_stream_reset(stream, &args, sizeof(args));
                (void)nghttp3_conn_shutdown_stream_read(sc->cc->h3conn, sc->h3_sid);
                nghttp3_conn_shutdown_stream_write(sc->cc->h3conn, sc->h3_sid);
                PollsetDetachStream(sc, "server shutdown: not dispatched");
            }
        }
    }
}

/*
 *----------------------------------------------------------------------
 *
 * QuicDriverHasLiveRequests --
 *
 *      Check whether any active QUIC connection still has a request
 *      stream that needs servicing before transport shutdown.
 *
 * Results:
 *      NS_TRUE if at least one request stream keeps its connection
 *      alive, NS_FALSE otherwise.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static bool
QuicDriverHasLiveRequests(const NsTLSH3Config *h3)
{
    size_t i;

    for (i = 0u; i < h3->conns.size; i++) {
        ConnCtx *cc = h3->conns.data[i];

        if (quic_conn_has_live_requests(cc)) {
            return NS_TRUE;
        }
    }
    return NS_FALSE;
}

/*
 *----------------------------------------------------------------------
 *
 * QuicDriverForceCloseTime --
 *
 *      Leave time to attempt CONNECTION_CLOSE and release resources before
 *      the main thread stops waiting for the driver. Reserve 10% of the
 *      budget available when the stop was published, with a 50 ms minimum
 *      and a 250 ms maximum. Use the entire budget for close when less
 *      than 50 ms is available. The process deadline never moves.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Stores the absolute cutoff for graceful draining in forcePtr.
 *
 *----------------------------------------------------------------------
 */
static void
QuicDriverForceCloseTime(const Ns_Time *startedPtr, const Ns_Time *deadlinePtr,
                         Ns_Time *forcePtr)
{
    Ns_Time budget;

    *forcePtr = *startedPtr;
    if (Ns_DiffTime(deadlinePtr, startedPtr, &budget) > 0) {
        long reserve;

        if (budget.sec >= 3) {
            reserve = 250000L;
        } else {
            const long usec = (long)budget.sec * 1000000L + budget.usec;

            reserve = MIN(250000L, MAX(50000L, usec / 10L));
        }

        *forcePtr = *deadlinePtr;
        forcePtr->usec -= reserve;
        Ns_AdjTime(forcePtr);
        if (Ns_DiffTime(forcePtr, startedPtr, NULL) < 0) {
            *forcePtr = *startedPtr;
        }
    }
}

/*
 *----------------------------------------------------------------------
 *
 * QuicDriverPoll --
 *
 *      Poll OpenSSL for QUIC events and check for a server stop between
 *      short waits. SSL_poll() cannot watch the driver's trigger socket.
 *      Slice the wait at 10 ms so an idle poll cannot hide a short shutdown
 *      budget. Keep the original poll timeout for the caller's maintenance
 *      pass; an empty intermediate slice only checks the stop flag.
 *      This bounds the poll wait, but cannot ensure the thread runs in time.
 *
 * Results:
 *      The SSL_poll() result, or -1 if a stop request was observed between
 *      slices. The caller must recheck the driver flags before polling again.
 *
 * Side effects:
 *      Updates the pollset's returned events and the count in resultPtr.
 *
 *----------------------------------------------------------------------
 */
static int
QuicDriverPoll(Driver *drvPtr, NsTLSH3Config *h3, size_t numitems,
               const struct timeval *timeoutPtr, size_t *resultPtr)
{
    static const struct timeval maxSlice = {0, 10000};
    struct timeval              slice = *timeoutPtr;
    Ns_Time                     end;
    int                         rc;

    if (slice.tv_sec == 0 && slice.tv_usec <= maxSlice.tv_usec) {
        return SSL_poll(h3->poll_items, numitems, sizeof(SSL_POLL_ITEM),
                        &slice, SSL_POLL_FLAG_NO_HANDLE_EVENTS, resultPtr);
    }

    Ns_GetTime(&end);
    Ns_IncrTime(&end, (time_t)timeoutPtr->tv_sec, (long)timeoutPtr->tv_usec);
    slice = maxSlice;
    for (;;) {
        Ns_Time now, left;
        bool    stopping;

        rc = SSL_poll(h3->poll_items, numitems, sizeof(SSL_POLL_ITEM),
                      &slice, SSL_POLL_FLAG_NO_HANDLE_EVENTS, resultPtr);
        if (rc != 1 || *resultPtr > 0u) {
            break;
        }

        Ns_MutexLock(&drvPtr->lock);
        stopping = (drvPtr->flags & NS_DRIVER_THREAD_SHUTDOWN) != 0u;
        Ns_MutexUnlock(&drvPtr->lock);
        if (stopping) {
            rc = -1;
            break;
        }

        Ns_GetTime(&now);
        if (Ns_DiffTime(&end, &now, &left) <= 0) {
            break;
        }
        if (left.sec == 0 && left.usec < maxSlice.tv_usec) {
            NsTimeToTimeval(&left, &slice);
        }
    }
    return rc;
}

/*
 *----------------------------------------------------------------------
 *
 * QuicDriverFinishShutdown --
 *
 *      Drive nonblocking QUIC shutdown so OpenSSL can flush pending
 *      output and close the connections within the server's shutdown
 *      deadline. Skip the stream flush when an incomplete request was
 *      rejected and the connection has no response to preserve. At
 *      the earlier cutoff, attempt a rapid close and stop waiting for
 *      the peer. Use any remaining budget to release resources when
 *      their owners finish.
 *
 * Results:
 *      NS_TRUE if all transport resources were released. NS_FALSE if
 *      outstanding delivery references require resources to remain
 *      valid until process exit.
 *
 * Side effects:
 *      Closes connections and wakes blocked producers as streams are
 *      detached. Releases the listeners, wake socket, and pollset when
 *      no outstanding delivery can still use them.
 *
 *----------------------------------------------------------------------
 */
static bool
QuicDriverFinishShutdown(Driver *drvPtr, NsTLSConfig *dc,
                         TCL_SIZE_T nrBindaddrs, const Ns_Time *forcePtr,
                         const Ns_Time *deadlinePtr)
{
    NsTLSH3Config *h3 = &dc->u.h3;
    struct pollfd  fds[MAX_LISTEN_ADDR_PER_DRIVER];
    TCL_SIZE_T     j;
    Ns_Time        peerDeadline;

    /*
     * Give clients a short opportunity to consume their final response
     * and act on GOAWAY before initiating transport close ourselves.
     * This wait never extends the server's deadline.
     */
    Ns_GetTime(&peerDeadline);
    Ns_IncrTime(&peerDeadline, 0, 250000);

    for (j = 0; j < nrBindaddrs; j++) {
        fds[j].fd = drvPtr->listenfd[j];
        fds[j].events = POLLIN;
        fds[j].revents = 0;
    }

    for (;;) {
        Ns_Time        now, left;
        const Ns_Time *waitUntil;
        bool           forceClose;
        size_t         i = 0u, rapidAttempts = 0u;

        Ns_GetTime(&now);
        forceClose = Ns_DiffTime(forcePtr, &now, NULL) <= 0;

        while (i < h3->conns.size) {
            ConnCtx                   *cc = h3->conns.data[i];
            SSL                       *conn = cc->h3ssl.conn;
            const SSL_SHUTDOWN_EX_ARGS args = {
                .quic_error_code = NGHTTP3_H3_NO_ERROR,
                .quic_reason = "server shutdown"
            };
            uint64_t                  flags = SSL_SHUTDOWN_FLAG_NO_BLOCK;
            int                       rc, sslError = SSL_ERROR_NONE;

            if (forceClose) {
                flags |= SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_STREAM_FLUSH;
            } else if (Ns_DiffTime(&peerDeadline, &now, NULL) > 0) {
                flags |= SSL_SHUTDOWN_FLAG_WAIT_PEER;
            } else if (cc->shutdown_rejected_incomplete && !cc->preserve_response) {
                /*
                 * The rejected request has no response to deliver. Do not
                 * wait for acknowledgement of control stream output such
                 * as GOAWAY. Keep the normal flush if a response may have
                 * been sent: OpenSSL can still have unacknowledged bytes
                 * after the request stream has left our pollset.
                 */
                flags |= SSL_SHUTDOWN_FLAG_NO_STREAM_FLUSH;
            }

            ERR_clear_error();
            rc = SSL_shutdown_ex(conn, flags, &args, sizeof(args));
            if (forceClose) {
                (void)SSL_handle_events(conn);
                rapidAttempts++;
            } else if (rc < 0) {
                sslError = SSL_get_error(conn, rc);
            }

            if (forceClose || rc == 1
                || (rc < 0 && sslError != SSL_ERROR_WANT_READ
                    && sslError != SSL_ERROR_WANT_WRITE)) {
                h3_conn_mark_closing(cc);
                /* Removes cc from h3->conns; revisit its index. */
                PollsetReapConnection(dc, cc, "server shutdown");
            } else {
                i++;
            }
        }

        if (rapidAttempts > 0u) {
            Ns_Log(Notice, "%s: attempted rapid HTTP/3 close for %zu connection(s)",
                   drvPtr->threadName, rapidAttempts);
        }

        /*
         * Free streams before their parent connections. The sweep leaves
         * delivery-owned streams (and their parents) on the deferred list.
         */
        PollsetFreeDeadItems(dc);
        if (h3->conns.size == 0u && h3->dead_items.size == 0u) {
            break;
        }
        Ns_GetTime(&now);
        if (forceClose && Ns_DiffTime(deadlinePtr, &now, NULL) <= 0) {
            Ns_Log(Notice, "H3: retaining driver resources for outstanding deliveries at shutdown");
            return NS_FALSE;
        }

        waitUntil = forceClose ? deadlinePtr : forcePtr;
        if (nrBindaddrs > 0 && Ns_DiffTime(waitUntil, &now, &left) > 0) {
            time_t ms = Ns_TimeToMilliseconds(&left);

            /*
             * Wake on a QUIC datagram, and tick periodically for OpenSSL's
             * timers and delivery references that are released by workers.
             */
            (void)ns_poll(fds, (NS_POLL_NFDS_TYPE)nrBindaddrs, (long)(ms > 20 ? 20 : ms));
        }
    }

    for (j = 0; j < nrBindaddrs; j++) {
        /* SSL_set_fd() installed a non-owning BIO. */
        SSL_free(h3->ssl_items.data[j]);
        ns_sockclose(drvPtr->listenfd[j]);
        drvPtr->listenfd[j] = NS_INVALID_SOCKET;
    }
    if (h3->waker_fd != NS_INVALID_SOCKET) {
        ns_sockclose(h3->waker_fd);
        h3->waker_fd = NS_INVALID_SOCKET;
    }
    PollsetFree(dc);
    h3->nr_listeners = 0u;
    h3->npoll = (size_t)-1;
    return NS_TRUE;
}

/*
 *----------------------------------------------------------------------
 *
 * QuicThread --
 *
 *      Main event-loop thread for the HTTP/3/QUIC driver using the
 *      OpenSSL QUIC APIs. Created via Ns_ThreadCreate() in driver.c,
 *      it initializes nghttp3 callbacks/allocators, signals driver
 *      readiness, and then repeatedly:
 *
 *        - polls all listener, connection, and stream SSL* objects via
 *          SSL_poll();
 *        - drives QUIC timers/state with SSL_handle_events();
 *        - accepts new QUIC connections/streams when signaled (IC/ISB/ISU);
 *        - advances TLS handshakes (OSB/OSU) and configures server uni streams;
 *        - services readable streams (R) and schedules writers (W);
 *        - handles error/edge conditions (EC/ECD/ER/EW/EL) and performs
 *          orderly teardown;
 *        - performs post-loop maintenance (PollsetSweep/Consolidate) and
 *          updates per-connection poll interest.
 *
 *      The loop adapts its poll timeout between an idle timeout and a
 *      shorter "drain" timeout depending on whether any connection has
 *      pending write work or producer resumption to flush.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      - Modifies driver state/flags and broadcasts readiness/stop to listeners.
 *      - Accepts connections/streams; creates and frees ConnCtx/StreamCtx.
 *      - Reads from and writes to UDP sockets through OpenSSL's QUIC engine.
 *      - Updates poll masks, moves items within internal poll arrays, and
 *        frees SSL objects during sweep.
 *      - Emits diagnostic logs for state transitions, errors, and I/O.
 *
 *----------------------------------------------------------------------
 */
static void
QuicThread(void *arg)
{
    Driver             *drvPtr = (Driver*)arg;
    TCL_SIZE_T          nrBindaddrs;
    NsTLSConfig        *templateDc = drvPtr->arg, *dc;
    SSL_CTX            *h3ctx;
    bool                draining = NS_FALSE;
    Ns_Time             deadline = {0, 0};
    Ns_Time             forceCloseAt = {0, 0};
    unsigned int        flags = NS_DRIVER_THREAD_STARTED;
    H3NoProgressWatch   watch = {0u, NS_FALSE};
    uint64_t            previous_epoch;
    Ns_Time             last_progress_time;
    bool                idle_reported = NS_FALSE;
    NsTLSH3Config      *h3;
    static const struct timeval no_wait = {0, 0};
    const struct timeval       *polltimeout_ptr;

    Ns_ThreadSetName("-driver:%s:%s-", drvPtr->type, drvPtr->threadName);
    Ns_Log(Notice, "starting %s", drvPtr->threadName);

    Ns_MutexLock(&quicDriverInitLock);
    if (templateDc->driver == NULL) {
        templateDc->driver = (Ns_Driver *)drvPtr;
    }
    Ns_MutexUnlock(&quicDriverInitLock);

    dc = TLSConfigClone(templateDc);
    assert(dc->driver != NULL);
    h3 = &dc->u.h3;

    drvPtr->arg = dc;
    previous_epoch = h3->progress_epoch;
    Ns_GetTime(&last_progress_time);

    Ns_Log(Ns_LogQuicDebug,
           "H3 driver start: thread %lx drvPtr %p dc %p h3state %p",
           Ns_ThreadId(),
           (void *)drvPtr,
           (void *)dc,
           (void *)h3);

    nrBindaddrs = NsDriverBindAddresses(drvPtr);

    if (nrBindaddrs > 0) {
        NsDriverStartSpoolers(drvPtr);
        flags |= NS_DRIVER_THREAD_READY;
    } else {
        flags |= (NS_DRIVER_THREAD_FAILED | NS_DRIVER_THREAD_SHUTDOWN);
    }

    Ns_MutexLock(&drvPtr->lock);
    drvPtr->flags |= flags;
    Ns_CondBroadcast(&drvPtr->cond);
    Ns_MutexUnlock(&drvPtr->lock);

    h3ctx = dc->ctx;          // defined by Listen()

    (void) h3ctx;

    /*
     * At this time, the following things happened already:
     *  - SSL listener created
     *  - listener connected for the UDP socket
     *  - listener is listening via SSL_listen
     *  - listener is nonblocking
     */
    h3_callbacks.recv_settings        = on_recv_settings;
    h3_callbacks.begin_headers        = on_begin_headers;
    h3_callbacks.recv_header          = on_recv_header;
    h3_callbacks.end_headers          = on_end_headers;
    h3_callbacks.recv_data            = on_recv_data;
    h3_callbacks.end_stream           = on_end_stream;
    h3_callbacks.acked_stream_data    = on_acked_stream_data;
    h3_callbacks.stream_close         = on_stream_close;
    h3_callbacks.reset_stream         = on_reset_stream;
    h3_callbacks.deferred_consume     = on_deferred_consume;

    h3_mem.user_data = NULL;
    h3_mem.malloc    = h3_malloc_cb;
    h3_mem.free      = h3_free_cb;
    h3_mem.calloc    = h3_calloc_cb;
    h3_mem.realloc   = h3_realloc_cb;

    polltimeout_ptr = &h3->settings.idle_timeout;

    while (nrBindaddrs > 0) {
        int                   i, rc;
        size_t                poll_result_count = SIZE_MAX, numitems;
        uint64_t              processed_event = 0;
        bool                  justStartedDrain = NS_FALSE;
        struct timeval        deadlineTimeout;
        const struct timeval *thisTimeout = polltimeout_ptr;

        if (!draining) {
            Ns_MutexLock(&drvPtr->lock);
            draining = (drvPtr->flags & NS_DRIVER_THREAD_SHUTDOWN) != 0u;
            if (draining) {
                deadline = drvPtr->shutdownDeadline;
                QuicDriverForceCloseTime(&drvPtr->shutdownStarted, &deadline, &forceCloseAt);
            }
            Ns_MutexUnlock(&drvPtr->lock);

            justStartedDrain = draining;
        }
        if (draining) {
            Ns_Time now, left;

            Ns_GetTime(&now);
            if (Ns_DiffTime(&forceCloseAt, &now, &left) <= 0
                || (!justStartedDrain && !QuicDriverHasLiveRequests(h3))) {
                break;
            }
            if (justStartedDrain) {
                Ns_Log(Notice, "%s: draining HTTP/3 connections", drvPtr->threadName);
                QuicDriverStartDrain(dc);
                thisTimeout = &no_wait;
            } else {
                NsTimeToTimeval(&left, &deadlineTimeout);
                if (deadlineTimeout.tv_sec < thisTimeout->tv_sec
                    || (deadlineTimeout.tv_sec == thisTimeout->tv_sec
                        && deadlineTimeout.tv_usec < thisTimeout->tv_usec)) {
                    thisTimeout = &deadlineTimeout;
                }
            }
        }

        /*
         * Process all the streams
         * the first one is the connection if we get something here is a new stream
         */

        numitems = PollsetCount(dc);

        /*Ns_Log(Ns_LogQuicDebug, "[%lld] H3D calling SSL_poll with %ld items timeout " NS_TIME_FMT,
               (long long)dc->iter, numitems,
               (int64_t)polltimeout_ptr->tv_sec, (long)polltimeout_ptr->tv_usec
               );*/

        dc->iter++;
        //if (dc->iter>10000) { char *p=NULL; *p=0; }
#ifdef QUIC_MEM_STATS
        if (dc->iter % 1000 == 0 || numitems < 2) {
            QuicMemStatsLog(dc->iter);
            NsWriterMemStatsLog(dc->iter);
            NsSharedCounterStatsLog(dc->iter);
        }
#endif

        ERR_clear_error();
        errno = 0;

        /*
        if (Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
            size_t nconn = 0u;
            size_t nbidi = 0u;
            size_t ncontrol = 0u;
            size_t nqenc = 0u;
            size_t nqdec = 0u;
            size_t nclientuni = 0u;
            size_t nother = 0u;

            for (size_t i = h3->nr_listeners;
                 i < h3->ssl_items.size;
                 i++) {
                SSL       *ssl = h3->ssl_items.data[i];
                StreamCtx *sc;
                ConnCtx   *cc;

                if (ssl == NULL) {
                    continue;
                }

                sc = SSL_get_ex_data(ssl, h3->sc_idx);
                cc = SSL_get_ex_data(ssl, h3->cc_idx);

                if (sc == NULL) {
                    if (cc != NULL && ssl == cc->h3ssl.conn) {
                        nconn++;
                    } else {
                        nother++;
                    }
                    continue;
                }

                switch (sc->kind) {
                case H3_KIND_BIDI_REQ:
                    nbidi++;
                    break;
                case H3_KIND_CTRL:
                    ncontrol++;
                    break;
                case H3_KIND_QPACK_ENCODER:
                    nqenc++;
                    break;
                case H3_KIND_QPACK_DECODER:
                    nqdec++;
                    break;
                case H3_KIND_CLIENT_UNI:
                    nclientuni++;
                    break;
                case H3_KIND_UNKNOWN:
                    nother++;
                    break;
                }
            }

            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] active H3 objects: conn %zu bidi %zu control %zu "
                   "qenc %zu qdec %zu client-uni %zu other %zu",
                   (long long)dc->iter,
                   nconn, nbidi, ncontrol, nqenc, nqdec, nclientuni, nother);
        }
        */

        rc = QuicDriverPoll(drvPtr, h3, numitems, thisTimeout, &poll_result_count);
        if (rc < 0) {
            /* Observe the newly published stop before handling more events. */
            continue;
        }

        /*Ns_Log(Ns_LogQuicDebug, "[%lld] H3D SSL_poll returns rc %d with %ld items with events"
          (long long)dc->iter, rc, poll_result_count);*/

        if (rc == 1
            && poll_result_count > 0u
            && watch.iterations >= H3_NO_PROGRESS_LIMIT
            && !watch.reported) {
            QuicLogNoProgress(dc, numitems, poll_result_count,
                              watch.iterations, polltimeout_ptr);
            watch.reported = NS_TRUE;
        }

        if (poll_result_count > 0u && Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
            for (i = 0; i < (int)numitems; i++) {
                SSL           *s       = h3->ssl_items.data[i];
                SSL_POLL_ITEM *item    = &h3->poll_items[i];
                uint64_t       revents = item->revents;
                uint64_t       events  = item->events;
                Tcl_DString    ds1, ds2;
                ConnCtx       *cc = NULL;
                StreamCtx     *sc = NULL;

                if (s != NULL) {
                    sc = SSL_get_ex_data(s, h3->sc_idx);
                    if (sc != NULL) {
                        cc = sc->cc;
                    } else {
                        cc = SSL_get_ex_data(s, h3->cc_idx);
                    }
                }

                Tcl_DStringInit(&ds1);
                Tcl_DStringInit(&ds2);
                Ns_Log(Ns_LogQuicDebug, "[%lld] H3D poll item %d: s %p (%s)"
                       " events %04" PRIx64 " %s"
                       " revents %04" PRIx64 " %s",
                       (long long)dc->iter, i,
                       (void*)s,
                       cc == NULL ? "listener" :
                       s == cc->h3ssl.conn ? "conn" :
                       (s != NULL && sc != NULL) ? H3StreamKind_str(sc->kind) : "hole",
                       events, DStringAppendSslPollEventFlags(&ds1, events),
                       revents, DStringAppendSslPollEventFlags(&ds2, revents)
                       );
                Tcl_DStringFree(&ds1);
                Tcl_DStringFree(&ds2);
            }
        }

        if (rc != 1) {
            unsigned long osslErr = ERR_peek_error();

            Ns_Log(Error,
                   "[%lld] H3D SSL_poll failed: poll_result_count=%zu "
                   "lib=%d reason=%d (%s)",
                   (long long)dc->iter,
                   poll_result_count,
                   osslErr != 0u ? ERR_GET_LIB(osslErr) : 0,
                   osslErr != 0u ? ERR_GET_REASON(osslErr) : 0,
                   osslErr != 0u && ERR_reason_error_string(osslErr) != NULL
                   ? ERR_reason_error_string(osslErr)
                   : "no OpenSSL error");

            /*
             * A nonzero poll_result_count may contain SSL_POLL_EVENT_F entries.
             * Do not discard these results before inspecting the poll items.
             */
            if (poll_result_count == 0u) {
                ERR_clear_error();
                continue;
            }
        }

        if (poll_result_count == 0) {
            /*
             * Apparently a timeout in the poll loop.
             */
            /*Ns_Log(Ns_LogQuicDebug, "[%lld] H3D timeout", (long long)dc->iter);*/

            (void)PollsetHandleListenerEvents(dc, poll_result_count);
        }

        /*
         * Process all the items we have polled. We have to be careful, in
         * cases, when items are deleted, since deletion causes a swap with
         * the last element. So we need some mark-for-delete (e.g. just
         * setting conns[i] to NULL) and perform the deletion (swap) in a
         * second step.
         *
         * Snapshot the polled values. Processing an event can add streams and
         * reallocate the pollset arrays, so pointers into these arrays must not
         * be retained across handler calls.
         */
        for (i = 0; i < (int)numitems; i++) {
            SSL           *s        = h3->ssl_items.data[i];
            uint64_t       revents  = h3->poll_items[i].revents;
            uint64_t       events   = h3->poll_items[i].events;
            ConnCtx       *cc;
            StreamCtx     *sc;
            Tcl_DString    ds;

            //Ns_Log(Ns_LogQuicDebug, "[%lld] H3D %p item %d: stream %p events %.8llx revents %.8llx",
            //       (long long)dc->iter, (void*)item, i, (void*)s, item->events, revents);

            if (s == NULL) {
                continue;                       /* hole created by PollsetMarkDead */
            }
            if (revents == SSL_POLL_EVENT_NONE) {
                continue;
            }

            if (h3->poll_items[i].desc.type == BIO_POLL_DESCRIPTOR_TYPE_NONE) {
                Ns_Log(Warning,
                       "[%lld] H3D poll item %d with descriptor type NONE "
                       "returned revents 0x%llx",
                       (long long)dc->iter,
                       i,
                       (unsigned long long)revents);
            }

            /*
             * First try to get sc from the stream. If we succeed, get cc from
             * sc; otherwise, try to get cc from the stream.
             */
            sc = SSL_get_ex_data(s, h3->sc_idx);
            if (sc != NULL) {
                cc = sc->cc;
            } else {
                cc = SSL_get_ex_data(s, h3->cc_idx);
            }

            if (cc == NULL && i > (int)h3->nr_listeners - 1 ) {
                Ns_Log(Ns_LogQuicDebug, "[%lld] H3D item %d: cannot get cc for stream %p",
                       (long long)dc->iter, i, (void*)s);
            }
            if (i > (int)h3->nr_listeners - 1) {
                assert(cc != NULL);
            }
            if (cc != NULL) {
                /*
                 * Log just for streams, not for listeners
                 */
                ossl_conn_maybe_log_first_shutdown(cc, "event processing");
            }

            /*Tcl_DStringInit(&ds);
              Ns_Log(Ns_LogQuicDebug, "[%lld] H3D item %d: revents %.8llx %s from stream %p",
              (long long)dc->iter, i, revents, DStringAppendSslPollEventFlags(&ds, revents), (void*)s);
              Tcl_DStringFree(&ds);*/

            processed_event = 0;

            if (Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
                Tcl_DStringInit(&ds);
                Ns_Log(Ns_LogQuicDebug, "[%lld] H3D processing poll item %d: s %p (%s)"
                       " revents %08" PRIx64 " %s",
                       (long long)dc->iter, i,
                       (void*)s,
                       cc == NULL ? "listener" :
                       s == cc->h3ssl.conn ? "conn" :
                       sc != NULL ? H3StreamKind_str(sc->kind) : "???",
                       revents, DStringAppendSslPollEventFlags(&ds, revents)
                       );
                Tcl_DStringFree(&ds);
            }

            if (revents & SSL_POLL_EVENT_IC) {
                // incoming connection
                Ns_Log(Ns_LogQuicDebug, "[%lld] H3D item %d: received POLL_EVENT_IC provided cc %p", (long long)dc->iter, i, (void*)cc);

                if (!draining) {
                    quic_conn_handle_ic(s, drvPtr);
                }

                cc = SSL_get_ex_data(s, h3->cc_idx);
                Ns_Log(Ns_LogQuicDebug, "[%lld] H3D item %d: received POLL_EVENT_IC processed", (long long)dc->iter, i);
                processed_event |= SSL_POLL_EVENT_IC;
            }

            if ((revents & (SSL_POLL_EVENT_OSB | SSL_POLL_EVENT_OSU)) != 0u) {
                /*
                 * OSB/OSU report capacity for creating local streams. They are not
                 * handshake-progress events and are not used by this driver.
                 *
                 * Existing poll items may still report them after an interest-mask
                 * transition, so record the events as handled and ensure that they
                 * remain disarmed.
                 */
                processed_event |=
                    revents & (SSL_POLL_EVENT_OSB | SSL_POLL_EVENT_OSU);

                assert(cc != NULL);
                PollsetUpdateConnPollInterest(cc);
            }

            if (revents & (SSL_POLL_EVENT_ISB | SSL_POLL_EVENT_ISU)) {
                /*
                 * Incoming bidi or uni stream
                 */
                if (revents & SSL_POLL_EVENT_ISB) {
                    processed_event |= SSL_POLL_EVENT_ISB;
                }
                if (revents & SSL_POLL_EVENT_ISU) {
                    processed_event |= SSL_POLL_EVENT_ISU;
                }

                if (!cc->handshake_done) {
                    Ns_Log(Ns_LogQuicDebug, "[%lld] H3D[%d] Deferring ISB|ISU until handshake completes",
                           (long long)dc->iter, i);
                } else {
                    unsigned accepted = 0;
                    const unsigned max_accept = 64; /* starvation guard */

                    Ns_Log(Ns_LogQuicDebug, "[%lld] H3D item %d: processing ISB|ISU,"
                           " attempting to accept %ld streams %s",
                           (long long)dc->iter, i, SSL_get_accept_stream_queue_len(cc->h3ssl.conn),
                           (revents & SSL_POLL_EVENT_EC) != 0 ? " with EC" : "");

                    for (;;) {
                        SSL *stream;

                        if (accepted >= max_accept) {
                            Ns_Log(Ns_LogQuicDebug, "[%lld] H3D item %d: accepted %u streams (cap), will continue next tick",
                                   (long long)dc->iter, i, accepted);
                            break;
                        }
                        stream = SSL_accept_stream(cc->h3ssl.conn, 0);
                        if (stream == NULL) {
                            quic_stream_accepted_null(cc);
                            break;  /* always exit loop on stream == NULL */

                        } else {
                            int st = SSL_get_stream_type(stream);
                            ++accepted;
                            if (st == SSL_STREAM_TYPE_BIDI && draining) {
                                const SSL_STREAM_RESET_ARGS args = {
                                    .quic_error_code = NGHTTP3_H3_REQUEST_REJECTED
                                };

                                (void)SSL_stream_reset(stream, &args, sizeof(args));
                                SSL_free(stream);

                            } else if (st == SSL_STREAM_TYPE_READ || st == SSL_STREAM_TYPE_BIDI) {
                                H3StreamKind kind = st == SSL_STREAM_TYPE_READ
                                    ? H3_KIND_CLIENT_UNI : H3_KIND_BIDI_REQ;
                                StreamCtx *streamCtx = PollsetAddStreamRegister(cc, stream, kind);

                                if (unlikely(streamCtx == NULL)) {
                                    /*
                                     * The caller still owns this stream. A UNI
                                     * stream may be a required HTTP/3 stream;
                                     * close the connection on setup failure.
                                     */
                                    SSL_free(stream);
                                    quic_conn_enter_shutdown(cc, "incoming stream registration failed",
                                                             NGHTTP3_H3_INTERNAL_ERROR);
                                    goto skip;
                                }
                                QuicMemStatsIncr(&quicMemStats.counters.accept_stream);
                                if (kind == H3_KIND_BIDI_REQ) {
                                    Ns_Log(Ns_LogQuicDebug,
                                           "[%lld] H3D item %d: registered BIDI with cc %p sc %p nsSock %p",
                                           (long long)dc->iter, i, (void *)cc, (void *)streamCtx,
                                           (void *)streamCtx->nsSock);
                                }

                            } else {
                                Ns_Log(Warning, "[%lld] H3D item %d: unexpected incoming stream"
                                       " with type %s", (long long)dc->iter, i, ossl_quic_stream_type_str(st));
                                SSL_shutdown(stream);
                                SSL_free(stream);
                            }
                        }
                        ossl_conn_maybe_log_first_shutdown(cc, "accept_and_register_new_stream DONE");
                    }
                }
            }

            if (revents & SSL_POLL_EVENT_R) {
                //Ns_Log(Ns_LogQuicDebug, "[%lld] H3D[%lld] item %d: processing R", (long long)dc->iter, (long long)sid, i);
                processed_event |= SSL_POLL_EVENT_R;

                if (quic_stream_handle_r(cc, s)) {
                    /* stream became dead; skip further work on this slot */
                    goto skip;
                }
            }

            if ((revents & SSL_POLL_EVENT_W) != 0u) {
                Ns_Log(Ns_LogQuicDebug,
                       "[%lld] H3[%lld] processing W",
                       (long long)dc->iter,
                       (long long)sc->quic_sid);

                /*
                 * W is level-triggered. Consume it before acting on the event.
                 */
                PollsetDisableWrite(dc, s, sc, "consume Event W");

                if (sc->transport_blocked) {
                    int rv;

                    /*
                     * Transport writability applies to request, control and QPACK
                     * streams alike.
                     */
                    rv = nghttp3_conn_unblock_stream(cc->h3conn, sc->h3_sid);

                    if (rv != 0) {
                        Ns_Log(Error,
                               "[%lld] H3[%lld] nghttp3_conn_unblock_stream failed: "
                               "%s; closing connection",
                               (long long)dc->iter,
                               (long long)sc->h3_sid,
                               nghttp3_strerror(rv));

                        /*
                         * The only documented failure is NGHTTP3_ERR_NOMEM. Connection
                         * processing cannot be resumed reliably. Shutdown also resets and
                         * wakes writers for the connection's streams through pollset reaping.
                         */
                        quic_conn_enter_shutdown(cc, "nghttp3_conn_unblock_stream failed", 0u);

                        processed_event |= SSL_POLL_EVENT_W;
                        goto skip;
                    }
                    sc->transport_blocked = NS_FALSE;
                    cc->wants_write = NS_TRUE;

                } else if (!StreamCtxIsServerUni(sc)) {
                    /*
                     * Logical application-data notification for a request stream.
                     */
                    SharedTxStatus status = SharedTxStatusRead(&sc->sh);

                    if (SharedTxStatusEOFReady(&status)) {
                        (void)h3_stream_maybe_finalize(sc, "event W");
                    } else {
                        SharedRequestResume(&cc->shared, &sc->sh, sc->h3_sid);
                        cc->wants_write = NS_TRUE;
                    }
                }

                /*
                 * An unblocked server-uni stream requires no additional handling.
                 * Its idle W interest has already been removed above.
                 */
                processed_event |= SSL_POLL_EVENT_W;
            }

            if ((revents & (SSL_POLL_EVENT_EC
                            |SSL_POLL_EVENT_ER
                            |SSL_POLL_EVENT_EW))
                && s == cc->h3ssl.conn) {
                processed_event |= (revents & ((SSL_POLL_EVENT_EC
                                                |SSL_POLL_EVENT_ER
                                                |SSL_POLL_EVENT_EW)));
                if (quic_conn_handle_e(cc, s, revents)) {
                   /*
                    * Avoid reprocessing this (now-dead) slot.
                    */
                    goto skip;
                }
            }

            if ((revents & (SSL_POLL_EVENT_ER|SSL_POLL_EVENT_EW))
                && (s != cc->h3ssl.conn)) {
                int64_t sid = (int64_t)SSL_get_stream_id(s);

                processed_event |= (revents & ((SSL_POLL_EVENT_ER|SSL_POLL_EVENT_EW)));
                if (sid >= 0) {
                    quic_stream_handle_e(cc, s, (uint64_t)sid, revents, events);
                    goto skip;
                }
            }

            if (revents & SSL_POLL_EVENT_EL) {
                processed_event |= (revents & ((SSL_POLL_EVENT_EL)));

                Ns_Log(Ns_LogQuicDebug, "[%lld] H3D item %d: Received EL, but not yet processed", (long long)dc->iter, i);
            }


            if (Ns_LogSeverityEnabled(Ns_LogQuicDebug) && revents != processed_event) {
                uint64_t sid = UINT64_MAX, not_processed = (revents & ~processed_event);
                Tcl_DString ds1;

                Tcl_DStringInit(&ds1);
                sid = SSL_get_stream_id(s);
                Tcl_DStringInit(&ds);
                Ns_Log(Ns_LogQuicDebug,
                       "[%lld] H3D item %d: s %p sid %lld"
                       " revents %08" PRIx64 " %s != %08" PRIx64
                       " -> NOT PROCESSED %s",
                       (long long)dc->iter,
                       i,
                       (void *)s,
                       (long long)sid,
                       revents,
                       DStringAppendSslPollEventFlags(&ds, revents),
                       processed_event,
                       DStringAppendSslPollEventFlags(&ds1, not_processed));
                Tcl_DStringFree(&ds);
                Tcl_DStringFree(&ds1);
            }

        skip:
            /*
             * Clear the returned events to avoid reprocessing this poll result.
             */
            h3->poll_items[i].revents = SSL_POLL_EVENT_NONE;
            //Ns_Log(Ns_LogQuicDebug, "[%lld] get next event", (long long)dc->iter);
        }

        /*
         * All events are processed
         *
         * Write to all connections that reported write demands.
         */
        //Ns_Log(Ns_LogQuicDebug, "[%lld] all events processed", (long long)dc->iter);

        {
            bool expecting_send   = NS_FALSE;
            bool immediate_work   = NS_FALSE;
            bool deferredDispatch = NS_FALSE;
            bool activeProducer   = NS_FALSE;

            /*
             * Allow producers to arm the next notification before scanning shared
             * work. Queue locks synchronize the work itself; this atomic value only
             * controls wakeup coalescing.
             */
            Ns_AtomicUint32StoreRelaxed(&h3->waker_pending, 0u);

            if (h3->conns.size > 0) {
                for (i = 0u; i < (int)h3->conns.size; i++) {
                    bool     has_resume;
                    ConnCtx *cc = h3->conns.data[i];

                    if (!cc->handshake_done && SSL_is_init_finished(cc->h3ssl.conn)) {
                        if (quic_conn_finish_handshake(cc) < 0) {
                            PollsetMarkDead(cc, cc->h3ssl.conn,
                                            "post-handshake HTTP/3 setup failed");
                            continue;
                        }
                    }

                    has_resume = SharedHasResumePending(&cc->shared);

                    if (poll_result_count > 0u) {
                        Ns_Log(Ns_LogQuicDebug,
                               "[%lld] all events processed conn[%d]"
                               " cc->expecting_send %d cc->wants_write %d"
                               " has resume pending %d",
                               (long long)dc->iter,
                               i,
                               cc->expecting_send,
                               cc->wants_write,
                               has_resume);
                    }

                    if (h3_conn_unblock_settings_waiters(cc)) {
                        immediate_work = NS_TRUE;
                    }

                    if (cc->expecting_send) {
                        Ns_Log(Ns_LogQuicDebug, "[%lld] H3D cc %p expecting send", (long long)dc->iter, (void*)cc);
                        expecting_send = NS_TRUE;
                        cc->expecting_send = NS_FALSE;
                    }

                    if (cc->wants_write || has_resume) {
                        cc->wants_write = h3_conn_write_step(cc);
                        Ns_Log(Ns_LogQuicDebug, "[%lld] H3D after h3_conn_write_step cc %p", (long long)dc->iter, (void*)cc);
                    }

                    /*
                     * Recheck because h3_conn_write_step() may consume existing
                     * resume entries or enqueue new local work. Pending resume work
                     * should be reconsidered without sleeping. wants_write alone may
                     * instead indicate that OpenSSL is waiting for transport progress.
                     */
                    has_resume = SharedHasResumePending(&cc->shared);

                    if (cc->wants_write || has_resume) {
                        expecting_send = NS_TRUE;
                    }
                    if (has_resume) {
                        immediate_work = NS_TRUE;
                    }

                    if (h3_conn_dispatch_ready_requests(cc)) {
                        deferredDispatch = NS_TRUE;
                    }
                    /*
                     * Processing may have transferred a request to a
                     * connection thread and established a new asynchronous
                     * response producer.
                     *
                     * Once activeProducer becomes true, no further connection scans are
                     * needed for timeout selection during this iteration.
                     */
                    if (h3->reuseport
                        && !activeProducer
                        && h3_conn_has_active_producer(cc)) {
                        activeProducer = NS_TRUE;
                    }

                    PollsetUpdateConnPollInterest(cc);
                }
            }


            if (immediate_work) {
                polltimeout_ptr = &no_wait;
            } else if (expecting_send || deferredDispatch) {
                polltimeout_ptr = &h3->settings.drain_timeout;
            } else if (activeProducer) {
                /*
                 * A response producer may enqueue work from another thread. Its wake
                 * datagram may reach a different SO_REUSEPORT listener, so periodically
                 * inspect this driver's shared queues.
                 */
                polltimeout_ptr = &h3->settings.drain_timeout;
            } else {
                polltimeout_ptr = &h3->settings.idle_timeout;
            }

            PollsetSweep(dc, poll_result_count);
            PollsetConsolidate(dc);
            PollsetValidate(dc, "after consolidation");


            {
                const uint64_t current_epoch = h3->progress_epoch;


                /*
                 * Idle  bookkeeping
                 */
                if (current_epoch != previous_epoch) {
                    Ns_GetTime(&last_progress_time);
                    idle_reported = NS_FALSE;
                }

                if (poll_result_count == 0u
                    && !idle_reported
                    && Ns_LogSeverityEnabled(Ns_LogQuicDebug)) {
                    Ns_Time now, elapsed, idle_limit;

                    Ns_GetTime(&now);
                    Ns_DiffTime(&now, &last_progress_time, &elapsed);

                    idle_limit.sec  = h3->settings.idle_timeout.tv_sec;
                    idle_limit.usec = h3->settings.idle_timeout.tv_usec;

                    /*
                     * Ns_DiffTime(t0, t1, ...) returns positive when t1 is later
                     * than t0.
                     */
                    if (Ns_DiffTime(&last_progress_time, &now, &elapsed) >= 0
                        && Ns_DiffTime(&idle_limit, &elapsed, NULL) >= 0) {
                        QuicLogIdlePollset(dc, PollsetCount(dc));
                        idle_reported = NS_TRUE;
                    }
                }

                /*
                 * No progress bookkeeping
                 */
               if (rc != 1
                    || poll_result_count == 0u
                    || current_epoch != previous_epoch) {
                    /*
                     * Real progress was observed, or SSL_poll genuinely timed out.
                     * Start a fresh detection episode.
                     */
                    watch.iterations = 0u;
                    watch.reported   = NS_FALSE;
                } else {
                    watch.iterations++;
                }

                previous_epoch = current_epoch;
            }

            //Ns_Log(Ns_LogQuicDebug, "[%lld] H3D after consolidate, npoll %ld", (long long)dc->iter, PollsetCount(dc));
        }
    }

    flags = NS_DRIVER_THREAD_STOPPED;
    if (!QuicDriverFinishShutdown(drvPtr, dc, nrBindaddrs, &forceCloseAt, &deadline)) {
        flags |= NS_DRIVER_THREAD_DEFERRED_CLEANUP;
    }
    Ns_Log(Notice, "exiting");

    Ns_MutexLock(&drvPtr->lock);
    drvPtr->flags |= flags;
    Ns_CondBroadcast(&drvPtr->cond);
    Ns_MutexUnlock(&drvPtr->lock);
}


/*
 *----------------------------------------------------------------------
 *
 * Listen --
 *
 *      Called by the NaviServer driver framework when the QUIC listener
 *      socket is brought up. This function opens a UDP socket bound to
 *      the specified address and port, attaches it to a nonblocking
 *      OpenSSL QUIC listener (`SSL_new_listener()`), and registers the
 *      listener as a permanent entry in the HTTP/3 pollset.
 *
 *      The listener SSL object is responsible for accepting incoming
 *      QUIC connections via SSL_poll() events (IC/F/EL/EC/ECD). Its
 *      file descriptor is integrated into the event loop and stored in
 *      the driver's NsTLSConfig (`dc`) structure.
 *
 * Results:
 *      Returns the opened UDP socket descriptor on success, or
 *      NS_INVALID_SOCKET on failure.
 *
 * Side effects:
 *      - Binds and configures a UDP socket for QUIC traffic.
 *      - Creates and initializes a QUIC listener (`SSL *listener`).
 *      - Sets nonblocking mode and receive buffer size.
 *      - Records listener address in `h3->waker_addr` for wakeups.
 *      - Inserts listener into the pollset and increments
 *        `h3->nr_listeners`.
 *      - Logs detailed initialization and error diagnostics.
 *
 *----------------------------------------------------------------------
 */
static NS_SOCKET
Listen(Ns_Driver *driver, const char *address, unsigned short port, int UNUSED(backlog), bool reuseport)
{
    NS_SOCKET      sock;
    SSL           *listener = NULL;
    NsTLSConfig   *dc = driver->arg;
    NsTLSH3Config *h3;

    assert(dc != NULL);
    h3 = &dc->u.h3;
    h3->reuseport = reuseport;

    sock = Ns_SockListenUdp(address, port, reuseport);
    Ns_Log(Ns_LogQuicDebug, "[%lld] H3 listen <%s> port %hu -> sock %d", (long long)dc->iter, address, port, sock);
    if (sock != NS_INVALID_SOCKET) {
        uint64_t domainFlags = 0u;
        size_t   idx;

        Ns_Log(Ns_LogQuicDebug, "[%lld] H3 listen has ctx %p", (long long)dc->iter, (void*)dc->ctx);
        if (dc->ctx != NULL) {
            dc->driver = driver;
            Ns_Log(Ns_LogQuicDebug, "[%lld] H3 listen set driver %p in dc %p", (long long)dc->iter, (void*)driver, (void*)dc);

            listener = SSL_new_listener(dc->ctx, h3->settings.validate_client_address
                                        ? 0u
                                        : SSL_LISTENER_FLAG_NO_VALIDATE);
            if (listener == NULL) {
                goto fail;
            }

#if defined(HAVE_OPENSSL_4_1)
            if (!SSL_set_feature_request_uint(listener,
                                              SSL_VALUE_QUIC_UDP_PAYLOAD_SIZE_MAX,
                                              dc->u.h3.settings.max_udp_payload_size)) {
                Ns_Log(Warning,
                       "H3 listener %p: SSL_set_feature_request_uint failed, cannot set max UDP payload size to %zu",
                       (void *)listener, dc->u.h3.settings.max_udp_payload_size);
            }
            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] H3 listener: local maximum UDP receive payload: %zu",
                   (long long)dc->iter, dc->u.h3.settings.max_udp_payload_size);
#endif
            if (SSL_get_domain_flags(listener, &domainFlags) == 1) {
                Ns_Log(Ns_LogQuicDebug, "H3 listener %p: effective QUIC domain flags "
                       "0x%llx, blocking mode %d",
                       (void *)listener,
                       (unsigned long long)domainFlags,
                       SSL_get_blocking_mode(listener));
            } else {
                Ns_Log(Warning,
                       "H3 listener %p: SSL_get_domain_flags failed",
                       (void *)listener);
            }

            OSSL_TRY(SSL_set_fd(listener, sock));
            OSSL_TRY(SSL_set_blocking_mode(listener, 0));
            if (!SSL_listen(listener)) {
                /* log error */
                goto fail;
            } else {
                struct sockaddr_storage sa;
                socklen_t slen = (socklen_t)sizeof(sa);

                if (getsockname(sock, (struct sockaddr *)&sa, &slen) == 0) {
                    if (Ns_SockaddrInAny((struct sockaddr *)&sa)) {
                        /*
                         * If bound to wildcard, replace with loopback of the same family
                         */
                        Ns_SockaddrSetLoopback((struct sockaddr *)&sa);
                    }

                    /* Store a copy in out driver/config for later sendto() */
                    memcpy(&h3->waker_addr, &sa, slen);
                    h3->waker_addrlen = slen;
                } else {
                    Ns_Log(Error, "H3 listen: getsockname() failed on fd %d", (int)sock);
                }
            }

        } else {
            Ns_Log(Error, "H3 context not initialized for <%s> %hu sock %d",
                   address, port, sock);
            goto fail;
        }

        Ns_Log(Ns_LogQuicDebug,
               "H3 driver %s: drvPtr %p dc %p socket %d",
               driver->threadName,
               (void *)driver,
               (void *)dc,
               sock);

        /*
         * Only one wake socket is needed per driver thread.
         */
        if (h3->waker_fd != NS_INVALID_SOCKET) {
            ns_sockclose(h3->waker_fd);
            h3->waker_fd = NS_INVALID_SOCKET;
        }
        if (h3->waker_addrlen > 0) {
            const struct sockaddr *sa =
                (const struct sockaddr *)&h3->waker_addr;

            h3->waker_fd = socket(sa->sa_family, SOCK_DGRAM, 0);
            if (h3->waker_fd == NS_INVALID_SOCKET) {
                Ns_Log(Error,
                       "H3: could not create wake socket: %s",
                       ns_sockstrerror(ns_sockerrno));
                goto fail;
            }
            (void) Ns_SockSetNonBlocking(h3->waker_fd);
        }

        (void) Ns_SockSetNonBlocking(sock);
        quic_udp_set_rcvbuf(sock, h3->settings.recvbufsize);
        quic_udp_set_sndbuf(sock, h3->settings.sendbufsize);

        /*
         * Set app data of listener ssl to listen fd
         */

        /* Add this listener as a permanent prefix entry in the pollset */
        idx = PollsetAdd(dc, listener,
                         SSL_POLL_EVENT_IC | SSL_POLL_EVENT_F | SSL_POLL_EVENT_EL |
                         SSL_POLL_EVENT_EC | SSL_POLL_EVENT_ECD,
                         /* maskf */   NULL,
                         /* label */   "listener",
                         /* kind  */   H3_KIND_UNKNOWN);

        h3->nr_listeners++;         /* remember how many listeners we pinned at the front */
        Ns_Log(Ns_LogQuicDebug, "[%lld] PollsetAdd for listener returned %ld, nr_listeners %ld npoll %ld",
               (long long)dc->iter, idx, h3->nr_listeners, PollsetCount(dc));

        ERR_clear_error();
    }
    return sock;
 fail:
    if (listener != NULL) {
        SSL_free(listener);
    }
    if (sock != NS_INVALID_SOCKET) {
        ns_sockclose(sock);
    }
    ERR_clear_error();
    return NS_INVALID_SOCKET;
}


/*
 *----------------------------------------------------------------------
 *
 * Accept --
 *
 *      Driver-level accept callback for the HTTP/3 (QUIC) listener.
 *      Unlike traditional TCP-based drivers, this function is invoked
 *      programmatically via NsSockAccept() rather than through a kernel
 *      accept() call, because QUIC operates over UDP.
 *
 *      The function associates the accepted socket with a freshly
 *      allocated QuicSockCtx, marks it as HTTP/3-aware (is_h3 = NS_TRUE),
 *      and stores the SSL or connection reference (if available).
 *      For OpenSSL 4+, the peer address is also bound to the QUIC
 *      connection via quic_conn_set_sockaddr().
 *
 * Results:
 *      Returns NS_DRIVER_ACCEPT_DATA to signal successful acceptance
 *      and readiness for further processing.
 *
 * Side effects:
 *      - Allocates a new QuicSockCtx and attaches it to the Ns_Sock.
 *      - Replaces the socket's arg pointer (previously SSL*) with the
 *        QuicSockCtx.
 *      - Optionally binds the QUIC peer address into the OpenSSL context.
 *      - Logs diagnostic information about the accepted socket.
 *
 *----------------------------------------------------------------------
 */
static NS_DRIVER_ACCEPT_STATUS
Accept(Ns_Sock *sock, NS_SOCKET listensock,
       struct sockaddr *saPtr, socklen_t *socklenPtr)
{
    QuicSockCtx *qctx;
    NsTLSConfig *dc = ((Sock *)sock)->drvPtr->arg;

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3 Accept sock %d arg %p", (long long)dc->iter, listensock, (void*)sock->arg);

    /*
     * Tag this Ns_Sock as H3 so later code (ns_conn version, etc.)
     * can tell it apart from H1
     */
    qctx        = ns_calloc(1, sizeof(*qctx));
    qctx->is_h3 = NS_TRUE;

    if (sock->arg != NULL) {
        qctx->ssl = sock->arg;

#if defined(HAVE_OPENSSL_4)
        quic_conn_set_sockaddr(sock->arg, saPtr, socklenPtr);
#else
        (void)saPtr;
        (void)socklenPtr;
#endif
    }

    /*
     * Change the sock->arg from ssl to qctx.
     */
    sock->arg  = qctx;
    sock->sock = listensock;

    return NS_DRIVER_ACCEPT_DATA;
}

/*
 *----------------------------------------------------------------------
 *
 * Recv --
 *
 *      Placeholder receive callback for the HTTP/3 (QUIC) driver.
 *      Invoked by the NaviServer driver framework when incoming data
 *      is expected to be read into the provided I/O vectors.
 *
 *      The function is not yet implemented.
 *
 *      Unlike TCP drivers, QUIC does not deliver application data
 *      directly through recv(); instead, datagrams are processed by
 *      OpenSSL's internal QUIC engine, which demultiplexes them into
 *      connections and streams. Therefore, this stub currently just
 *      calls PollsetHandleListenerEvents() to advance the QUIC reactor
 *      and will be expanded later to feed stream data into NaviServer's
 *      request layer.
 *
 * Results:
 *      Returns the total number of bytes received (currently always 0),
 *      or -1 on error or timeout.
 *
 * Side effects:
 *      - Drives OpenSSL's QUIC event handling for listener sockets.
 *      - Logs diagnostic information about pending QUIC I/O.
 *      - Triggers a controlled crash placeholder to highlight
 *        unimplemented functionality.
 *
 *----------------------------------------------------------------------
 */
static ssize_t
Recv(Ns_Sock *sock, struct iovec *bufs, int nbufs,
     Ns_Time *UNUSED(timeoutPtr), unsigned int UNUSED(flags))
{
    NsTLSConfig *dc = sock->driver->arg;
    ssize_t      produced_total = 0;

    if (nbufs <= 0) {
        /*
         * Nothing to fill, but still drive I/O so QUIC progresses
         */
    }

    // Not implemented yet, let the server crash to see how this was called
    Ns_Log(Ns_LogQuicDebug, "H3 Recv (sock %d) nbufs %d", sock->sock, nbufs);
    Ns_Log(Error, "H3 Recv (sock %d) %p nbufs %d -> NOT IMPLEMENTED YET", sock->sock, (void*)bufs, nbufs);
    (void)raise(SIGSEGV);

    /* Let OpenSSL pull UDP datagrams and dispatch internally */
    (void)PollsetHandleListenerEvents(dc, 1u);

    Ns_Log(Ns_LogQuicDebug, "H3 Recv (sock %d) returns %ld bytes", sock->sock, produced_total);
    return produced_total;
}

/*
 *----------------------------------------------------------------------
 *
 * Send --
 *
 *      Driver-level send callback for HTTP/3 (QUIC) streams.
 *      Called by the NaviServer driver framework to transmit response
 *      data from one or more I/O vectors. Unlike TCP-based drivers,
 *      this function does not call send() directly - it enqueues
 *      application data into the shared per-stream buffer, to be
 *      consumed asynchronously by the nghttp3 write loop.
 *
 *      The function also ensures that HTTP/3 response headers are staged
 *      exactly once per stream, sets appropriate readiness flags, and
 *      wakes the shared worker thread to drive the write path.
 *
 * Results:
 *      Returns the total number of bytes accepted for transmission,
 *      or -1 on internal error.
 *
 * Side effects:
 *      - May allocate or extend per-stream shared queues.
 *      - Marks headers as ready for submission (SharedHdrsSetReady()).
 *      - Enqueues body data via SharedEnqueueBody().
 *      - Optionally marks the stream as application-closed on NS_SEND_EOF.
 *      - Signals the QUIC pollset to enable write readiness.
 *      - Logs detailed diagnostic output for each send call.
 *
 *----------------------------------------------------------------------
 */
static ssize_t
Send(Ns_Sock *sock, const struct iovec *iov, int niov, unsigned int UNUSED(flags))
{
    NsTLSConfig *dc = sock->driver->arg;
    ssize_t      consumed = 0;
    StreamCtx   *sc;
    int          start_iov = 0, j;
    bool         need_resume = NS_FALSE;

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3 Send (sock %d) nbufs %d", (long long)dc->iter, sock->sock, niov);

    sc = StreamCtxFromSock(dc, sock);
    if (sc == NULL) {
        Ns_Log(Error, "h3: cannot determine H3 stream context from Ns_Sock structure");
        Ns_SetSockErrno(EPIPE);
        Ns_SockSetSendErrno(sock, EPIPE);
        return -1;
    }

    Ns_Log(Ns_LogQuicDebug,
           "[%lld] H3 Send: cc %p sc %p",
           (long long)dc->iter,
           (void *)sc->cc,
           (void *)sc);

    {
        const uint32_t ioState = H3_IO_STATE(sc);

        if ((ioState & (H3_IO_TX_FIN | H3_IO_RESET)) != 0u) {
            const unsigned long sendErrno =
                (ioState & H3_IO_RESET) != 0u ? NS_ECONNRESET : EPIPE;

            Ns_SockSetSendErrno(sock, sendErrno);

            Ns_Log(Ns_LogQuicDebug,
                   "[%lld] H3[%lld] Send rejected: terminal TX state 0x%02x, error %lu %s",
                   (long long)dc->iter,
                   (long long)sc->quic_sid,
                   (unsigned int)ioState,
                   sendErrno,
                   NsPosixErrorCodeName((int)sendErrno));
            return -1;
        }
    }

    /* Stage headers once, using the shared bit */
    if (Ns_AtomicUint32LoadRelaxed(&sc->hdrs_submitted) == 0u
        && !SharedHdrsIsReady(&sc->sh)) {
        SharedHdrsSetReady(&sc->sh);
        need_resume = NS_TRUE;
    }

    /* ----- Enqueue remaining body iovecs (or all if no headers were present) */
    for (j = start_iov; j < niov; ++j) {
        if (iov[j].iov_len > 0) {
            const size_t accepted =
                SharedEnqueueBody(&sc->sh, iov[j].iov_base,
                                  iov[j].iov_len, "send:body");

            consumed += (ssize_t)accepted;
            if (accepted > 0u) {
                need_resume = NS_TRUE;
            }
            if (accepted < iov[j].iov_len) {
                break;
            }
        }
    }

#ifdef PASSED_FLAGS_CAN_CONTAIN_EOF
    /*
     * We could simplify stream end handling when we get information via flags
     * that the current data is the last data chunk.
     */
    if (flags & NS_SEND_EOF) {
        SharedMarkClosedByApp(&sc->sh);
        need_resume  = NS_TRUE;
    }
#endif

    /* ----- One edge-triggered nudge to the consumer (nghttp3 resume) */
    if (need_resume) {
        SharedRequestResume(&sc->cc->shared, &sc->sh, sc->h3_sid);    /* put SID in ring */
        PollsetEnableWrite(dc, sc->ssl, sc, "Send: staged/enqueued");  /* per-stream W */
    }

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3 Send nbufs %d -> DONE (consumed %ld)",
           (long long)dc->iter, niov, consumed);
    return consumed;
}

/*
 *----------------------------------------------------------------------
 *
 * SendWait --
 *
 *      Wait for space in the stream's bounded response queue for a caller
 *      which explicitly permits blocking. The QUIC event loop continues
 *      draining the queue independently. Generic writers use SendReady()
 *      instead, and nonblocking connection channels do not call this hook.
 *
 * Results:
 *      NS_OK when sending can be retried, NS_TIMEOUT on expiry, or NS_ERROR
 *      on a terminal stream. Store the corresponding socket send error.
 *
 * Side effects:
 *      May suspend the producer until the low-water mark or termination.
 *      Never blocks the owning QUIC event loop.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
SendWait(Ns_Sock *sock, const Ns_Time *timeoutPtr)
{
    NsTLSConfig  *dc = sock->driver->arg;
    StreamCtx    *sc = StreamCtxFromSock(dc, sock);
    Ns_ReturnCode status;
    unsigned long errorCode = 0u;

    if (sc == NULL) {
        status = NS_ERROR;
        errorCode = EPIPE;
#if NS_ENABLE_THREAD_AFFINITY
    } else if (NS_TA_IS_OWNER(sc->cc, affinity)) {
        /* A blocking wait here would prevent this stream from draining. */
        status = NS_ERROR;
        errorCode = NS_EWOULDBLOCK;
#endif
    } else {
        status = SharedSendWait(&sc->sh, timeoutPtr);
        if (status == NS_TIMEOUT) {
            errorCode = NS_ETIMEDOUT;
        } else if (status != NS_OK) {
            errorCode = H3_IO_HAS(sc, H3_IO_RESET) ? NS_ECONNRESET : EPIPE;
        }
    }
    if (errorCode != 0u) {
        Ns_SockSetSendErrno(sock, errorCode);
        Ns_SetSockErrno((ns_sockerrno_t)errorCode);
    }

    return status;
}

/*
 *----------------------------------------------------------------------
 *
 * SendReady --
 *
 *      Determine the logical send readiness of an HTTP/3 stream for the
 *      generic writer. This function implements an
 *      Ns_DriverSendReadyProc callback registered by network drivers
 *      using NS_DRIVER_VERSION_7 or newer.
 *
 *      Readiness is based on the bounded per-stream response queue rather
 *      than on POLLOUT of the shared UDP socket. If the queue has reached
 *      its high-water mark, SharedSendReady() registers the supplied
 *      one-shot Ns_DriverSendWakeProc before reporting that the writer
 *      should park.
 *
 *      Missing or terminal streams are reported as ready so the writer
 *      enters Send(), observes the terminal condition, and terminates.
 *      Since the stream terminal state is maintained separately from the
 *      shared queue lock, the state is checked again after registering a
 *      wakeup. This prevents a reset or transmit completion immediately
 *      preceding registration from leaving the writer parked without a
 *      corresponding wakeup.
 *
 * Results:
 *      NS_TRUE when the stream can accept response data or is terminal;
 *      otherwise NS_FALSE, indicating that the writer should park.
 *
 * Side effects:
 *      May register or cancel a logical-send wakeup in the shared stream
 *      state.
 *
 *----------------------------------------------------------------------
 */
static bool
SendReady(Ns_Sock *sock, Ns_DriverSendWakeProc *wakeProc, void *wakeArg)
{
    NsTLSConfig *dc = sock->driver->arg;
    StreamCtx   *sc = StreamCtxFromSock(dc, sock);
    const uint32_t terminal = H3_IO_TX_FIN | H3_IO_RESET;

    if (sc == NULL
        || (H3_IO_STATE(sc) & (H3_IO_TX_FIN | H3_IO_RESET)) != 0u) {
        return NS_TRUE;
    }

    if (SharedSendReady(&sc->sh, wakeProc, wakeArg)) {
        return NS_TRUE;
    }

    /*
     * If termination preceded callback registration, no terminal wakeup
     * remains pending. Cancel the registration and let Send() report it.
     */
    if ((H3_IO_STATE(sc) & terminal) != 0u) {
        SharedSendCancel(&sc->sh, wakeArg);
        return NS_TRUE;
    }

    return NS_FALSE;
}

/*
 *----------------------------------------------------------------------
 *
 * SendCancel --
 *
 *      Cancel a previously registered logical-send wakeup for an HTTP/3
 *      stream. This function implements an Ns_DriverSendCancelProc
 *      callback registered by network drivers using NS_DRIVER_VERSION_7
 *      or newer.
 *
 *      The callback is invoked when the generic writer no longer waits
 *      on the stream and its wake callback argument must no longer be
 *      retained.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      May clear the matching writer wake registration from the shared
 *      stream state.
 *
 *----------------------------------------------------------------------
 */
static void
SendCancel(Ns_Sock *sock, void *wakeArg)
{
    NsTLSConfig *dc = sock->driver->arg;
    StreamCtx   *sc = StreamCtxFromSock(dc, sock);

    if (sc != NULL) {
        SharedSendCancel(&sc->sh, wakeArg);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * Keep --
 *
 *      HTTP/3 (QUIC) driver callback invoked by the NaviServer driver
 *      framework to determine whether a connection should be kept alive.
 *      In TCP-based drivers this is used to implement persistent
 *      connections, but in HTTP/3 each request stream runs over a
 *      multiplexed QUIC session managed independently of the driver.
 *
 *      This implementation is a stub that always returns NS_FALSE,
 *      since the QUIC layer itself handles session persistence and
 *      connection reuse.
 *
 * Results:
 *      Always returns NS_FALSE (no keep-alive).
 *
 * Side effects:
 *      None (only logs invocation for debugging).
 *
 *----------------------------------------------------------------------
 */
static bool
Keep(Ns_Sock *UNUSED(sock))
{
    Ns_Log(Ns_LogQuicDebug, "H3 Keep");
    return NS_FALSE;
}


/*
 *----------------------------------------------------------------------
 *
 * Close --
 *
 *      Handle completion of an HTTP/3 request socket by the NaviServer
 *      driver framework. HTTP/3 streams are multiplexed over a shared UDP
 *      socket, so this function does not close the underlying transport
 *      socket or modify the QUIC pollset.
 *
 *      A close without a stored send error marks normal producer
 *      completion, allowing the QUIC thread to drain the remaining body
 *      data and emit the stream FIN. A close carrying a send error, such
 *      as a generic-writer timeout, publishes an abort request so the
 *      QUIC thread shuts down nghttp3 response production and resets the
 *      affected stream.
 *
 *      In both cases a resume request is queued for processing by the
 *      QUIC thread. Poll-interest changes and stream teardown remain
 *      confined to that thread.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Marks the shared stream normally closed or abort-requested, wakes
 *      the QUIC thread through the resume queue, and detaches the
 *      per-request socket context.
 *
 *----------------------------------------------------------------------
 */
static void
Close(Ns_Sock *sock)
{
    NsTLSConfig        *dc;
    StreamCtx          *sc;
    const unsigned long sendErrno = Ns_SockGetSendErrno(sock);

    if (sock->driver == NULL) {
        return;
    }
    dc = sock->driver->arg;

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3 Close", (long long)dc->iter);

    sc = StreamCtxFromSock(dc, sock);
    if (sc == NULL || sc->ssl == NULL) {
        goto detach_sock;
    }

    Ns_Log(Ns_LogQuicDebug, "[%lld] H3 Close clearing expecting_send", (long long)dc->iter);

    /*
     * Do not modify the QUIC pollset from the producer/writer thread.
     * Abort/resume processing in the QUIC thread disables events and
     * detaches the stream.
     */
    /* PollsetDisableRead(dc, sc->ssl, sc, "Close"); */

    if (sendErrno == 0u) {
        /*
         * Mark "no more body data will be enqueued" (EOF once queues drain).
         */
        SharedMarkClosedByApp(&sc->sh);
    } else {
        SharedMarkAbortRequested(&sc->sh);
    }

    SharedRequestResume(&sc->cc->shared, &sc->sh, sc->h3_sid);

    Ns_Log(Ns_LogQuicDebug,
           "[%lld] H3[%lld] WRITER done: closed_by_app 1",
           (long long)dc->iter,
           (long long)sc->quic_sid);

    /*
     * Request a resume so the QUIC thread can drain queued data and emit
     * FIN when the queues become empty. Do not update poll interest here:
     * the stream may be detached concurrently, and the resume consumer
     * performs the required attachment check before enabling write
     * interest.
     */
    SharedRequestResume(&sc->cc->shared, &sc->sh, sc->h3_sid);

 detach_sock:
    /*
     * Detach the per-request socket context first. After this point no
     * driver callback can resolve this StreamCtx through the socket.
     */
    if (sock->arg != NULL) {
        Ns_Log(Ns_LogQuicDebug,
               "[%lld] H3 Close freeing %p",
               (long long)dc->iter,
               (void *)sock->arg);
        ns_free(sock->arg);
        sock->arg = NULL;
    }

    sock->sock = NS_INVALID_SOCKET;

    /*
     * A successfully dispatched socket is now owned by NaviServer's
     * connection close machinery. Remove the StreamCtx back-reference so
     * StreamCtxFree() does not release and recycle the same socket again.
     *
     * This must be the final access to sc in Close(): after clearing the
     * pointer, PollsetSweep() may destroy the stream context.
     */
    if (sc != NULL) {
        Ns_MutexLock(&sc->lock);
        if (sc->nsSock == sock) {
            sc->nsSock = NULL;
        }
        Ns_MutexUnlock(&sc->lock);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * ConnInfo --
 *
 *      HTTP/3 (QUIC) driver callback used by the NaviServer framework to
 *      provide connection details as a Tcl dictionary. This function is
 *      typically invoked by ns_conn commands (e.g., ns_conn info) to
 *      expose protocol and TLS-level metadata to Tcl scripts.
 *
 *      If a valid Ns_Sock and its associated QuicSockCtx are present,
 *      the returned dictionary includes:
 *        - httpversion: "3"
 *        - sslversion:  TLS/QUIC version string (e.g., "TLSv1.3")
 *        - cipher:      negotiated cipher suite name
 *        - servername:  SNI hostname (if present)
 *        - alpn:        negotiated ALPN protocol (e.g., "h3")
 *
 * Results:
 *      Returns a newly created Tcl_DictObj* containing connection
 *      metadata. The caller becomes owner of the object reference.
 *
 * Side effects:
 *      None (purely allocates a Tcl object and reads SSL metadata).
 *
 *----------------------------------------------------------------------
 */
static Tcl_Obj*
ConnInfo(Ns_Sock *sock)
{
    Tcl_Obj *resultObj;

    resultObj = Tcl_NewDictObj();

    if (sock != NULL && sock->arg != NULL) {
        QuicSockCtx *qctx = sock->arg;

        if (qctx->is_h3) {
            Tcl_DictObjPut(NULL, resultObj,
                           NsAtomObj(NS_ATOM_httpversion),
                           NsAtomObj(NS_ATOM_3));
        }
        if (qctx->ssl != NULL) {
            Tcl_DictObjPut(NULL, resultObj,
                           NsAtomObj(NS_ATOM_sslversion),
                           Tcl_NewStringObj(SSL_get_version(qctx->ssl), TCL_INDEX_NONE));
            Tcl_DictObjPut(NULL, resultObj,
                           NsAtomObj(NS_ATOM_cipher),
                           Tcl_NewStringObj(SSL_get_cipher(qctx->ssl), TCL_INDEX_NONE));
            Tcl_DictObjPut(NULL, resultObj,
                           NsAtomObj(NS_ATOM_servername),
                           Tcl_NewStringObj(SSL_get_servername(qctx->ssl, TLSEXT_NAMETYPE_host_name), TCL_INDEX_NONE));
            {
                const char  *alpnString;
                unsigned int alpnLength;

                SSL_get0_alpn_selected(qctx->ssl, (const unsigned char **)&alpnString, &alpnLength);
                Tcl_DictObjPut(NULL, resultObj,
                               NsAtomObj(NS_ATOM_alpn),
                               Tcl_NewStringObj(alpnString, (TCL_SIZE_T)alpnLength));
            }
            {
                Tcl_Obj *clientcertSummaryObj = Tcl_NewDictObj();

                NsTLSAddClientCertInfo(NULL, qctx->ssl, clientcertSummaryObj);
                Tcl_DictObjPut(NULL, resultObj,
                               NsAtomObj(NS_ATOM_clientcert),
                               clientcertSummaryObj);

            }
        }
    }

    return resultObj;
}

/*
 *----------------------------------------------------------------------
 *
 * ClientcertInfo --
 *
 *      Return detailed client certificate information for the given
 *      TLS socket as a Tcl dictionary object.
 *
 *      The function retrieves the SSL context from the socket-specific
 *      driver data (QuicSockCtx) and extracts client certificate
 *      information via NsTLSAddClientCertDetails().
 *
 * Results:
 *      Tcl_Obj * containing a dictionary with client certificate details.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static Tcl_Obj*
ClientcertInfo(Ns_Sock *sock)
{
    Tcl_Obj *resultObj;

    resultObj = Tcl_NewDictObj();
    if (sock != NULL) {
        QuicSockCtx *qctx = sock->arg;

        NsTLSAddClientCertDetails(NULL, qctx->ssl, resultObj);
    }

    return resultObj;
}

#else
NS_EXPORT Ns_ReturnCode Ns_ModuleInit(const char *UNUSED(server), const char *module) {
    Ns_Log(Warning, "OpenSSL 4.0.2 and nghttp3 are needed to load module '%s'", module);
    return NS_ERROR;
}

#endif /* NGHTTP3 && HAVE_OPENSSL_4_0_2 */

/*
 * Local Variables:
 * mode: c
 * c-basic-offset: 4
 * fill-column: 78
 * indent-tabs-mode: nil
 * End:
 */
