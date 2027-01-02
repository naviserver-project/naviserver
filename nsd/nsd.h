/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * The Initial Developer of the Original Code and related documentation
 * is America Online, Inc. Portions created by AOL are Copyright (C) 1999
 * America Online, Inc. All Rights Reserved.
 *
 */

#ifndef NSD_H
#define NSD_H

/*
 * Developer note:
 * Use the in-tree ns.h to ensure prototype consistency during builds.
 * Installed modules should include <ns.h> from the installation prefix.
 */
#include "../include/ns.h"
#include "nsatoms.h"

#if defined(HAVE_XLOCALE_H)
# include <xlocale.h>
#endif
#include <locale.h>

#define NS_TCLHTTP_CALLBACK_AS_STRING 1
//#define NS_DRIVER_MEM_STATS 1
//#define NS_ENABLE_THREAD_AFFINITY 1

/*
 * Constants
 */

#define NS_GLOBAL_CONFIG_PARAMETERS    "ns/parameters"
#define NS_CONFIG_THREADS              "ns/threads"

NS_EXTERN const char *NS_EMPTY_STRING;

/*
 * Driver thread states.
 */
#define NS_DRIVER_THREAD_STARTED          0x01u
#define NS_DRIVER_THREAD_READY            0x02u
#define NS_DRIVER_THREAD_STOPPED          0x04u
#define NS_DRIVER_THREAD_SHUTDOWN         0x08u
#define NS_DRIVER_THREAD_FAILED           0x10u
#define NS_DRIVER_THREAD_DEFERRED_CLEANUP 0x20u

/*
 * Request lifecycle state for connection introspection.
 */
typedef enum {
    NS_CONN_STATE_QUEUED,
    NS_CONN_STATE_PREPARING,
    NS_CONN_STATE_RUNNING,
    NS_CONN_STATE_FINISHING
} NsConnState;

/*
 * Various ADP option bits.
 */

#define ADP_SAFE          0x0000001u  /* Use Tcl_SafeEval for ADP */
#define ADP_SINGLE        0x0000002u  /* Combine blocks into a single script */
#define ADP_DEBUG         0x0000004u  /* Enable debugging */
#define ADP_EXPIRE        0x0000008u  /* Send Expires: now header on output */
#define ADP_CACHE         0x0000010u  /* Enable output caching */
#define ADP_TRACE         0x0000020u  /* Trace execution */
#define ADP_DETAIL        0x0000080u  /* Log connection details on error */
#define ADP_STRICT        0x0000100u  /* Strict error handling */
#define ADP_DISPLAY       0x0000200u  /* Display error messages in output stream */
#define ADP_TRIM          0x0000400u  /* Display error messages in output stream */
#define ADP_FLUSHED       0x0000800u  /* Some output has been sent */
#define ADP_ERRLOGGED     0x0001000u  /* Error message has already been logged */
#define ADP_AUTOABORT     0x0002000u  /* Raise abort on flush error */
#define ADP_ADPFILE       0x0004000u  /* Object to evaluate is a file */
#define ADP_STREAM        0x0008000u  /* Enable ADP streaming */
#define ADP_TCLFILE       0x0010000u  /* Object to evaluate is a Tcl file */
#define ADP_OPTIONMAX     0x1000000u  /* watermark for flag values */

typedef enum {
    ADP_OK =                     0,
    ADP_BREAK =                  1,
    ADP_ABORT =                  2,
    ADP_RETURN =                 3,
    ADP_TIMEOUT =                4
} AdpResult;

typedef struct NsUrlSpaceContext {
    const Ns_Set *headers;
    struct sockaddr *saPtr;
} NsUrlSpaceContext;

typedef struct _NsUrlSpaceContextSpec  NsUrlSpaceContextSpec;

/*
 * Managing streaming output via writer
 */
typedef enum {
    NS_WRITER_STREAM_NONE =        0,
    NS_WRITER_STREAM_ACTIVE =      1,
    NS_WRITER_STREAM_FINISH =      2
} NsWriterStreamState;

typedef enum {
    NS_COMPRESS_STATE_RELEASE = 0,
    NS_COMPRESS_STATE_RETAIN,
    NS_COMPRESS_STATE_POOL       /* Reserved; not implemented yet. */
} NsCompressStatePolicy;

#define MAX_URLSPACES                  16
#define MAX_LISTEN_ADDR_PER_DRIVER     16

#define NS_SET_SIZE                    ((unsigned)TCL_INTEGER_SPACE + 2u)
#define NS_MAX_RANGES                  32

#define CONN_TCLFORM                   0x01u  /* Query form set is registered for interp */
#define CONN_TCLHDRS                   0x02u  /* Input headers set is registered for interp */
#define CONN_TCLOUTHDRS                0x04u  /* Output headers set is registered for interp */
#define CONN_TCLAUTH                   0x08u  /* 'auth' headers set is registered for interp */
#define CONN_TCLHTTP                   0x10u  /* HTTP headers requested by ns_headers */

/*
 * Flags for 2nd arg of NsConnRequire()
 */
#define NS_CONN_REQUIRE_CONNECTED   0x0001u
#define NS_CONN_REQUIRE_OPEN        0x0002u
#define NS_CONN_REQUIRE_CONFIGURED  0x0004u
#define NS_CONN_REQUIRE_ALL         0x0007u

/*
 * The following is the default text/html content type
 * sent to the browser for html/adp etc. requests.
 */

#define NSD_TEXTHTML                   "text/html"

/*
 * The following result encodings can be used for NsEncodeObj
 */
typedef enum {
    NS_OBJ_ENCODING_HEX       = 1,
    NS_OBJ_ENCODING_BASE64URL = 2,
    NS_OBJ_ENCODING_BASE64    = 3,
    NS_OBJ_ENCODING_BINARY    = 4
} Ns_BinaryEncoding;

NS_EXTERN Ns_ObjvTable NS_binaryencodings[];

/*
 * Type definitions.
 */

typedef struct {
    const char *charset;
    TCL_SIZE_T  charsetLen;
    const char *boundary;
    TCL_SIZE_T  boundaryLen;
    const char *suffix;
    TCL_SIZE_T  suffixLen;
} NsContentTypeParams;

struct Sock;
struct NsServer;
typedef struct NsWriterSock NsWriterSock;

struct nsconf {
    const char *argv0;
    Tcl_Obj    *argvObj;
    const char *nsd;
    const char *name;
    const char *version;
    const char *home;
    const char *logDir;
    const char *binDir;
    const char *tmpDir;
    const char *configFile;
    const char *build;
    const char *formFallbackCharset;
    const char *outputCharset;
    const char *urlCharset;
    locale_t    locale;
    pid_t       pid;
    time_t      boot_t;
    char        hostname[255];
    char        address[NS_IPADDR_SIZE];
    Ns_Time     shutdowntimeout;
    int         listenbacklog;
    int         sockacceptlog;
    int         sanitize_logfiles;
    bool        reject_already_closed_or_detached_connection;
    bool        nocache;
    bool        homeInitialized;

    /*
     * Slot IDs for socket local storage.
     */

    uintptr_t   nextSlsId;

    /*
     * The following table holds the configured virtual servers.
     * The dstring maintains a Tcl list of the names.
     */

    Tcl_HashTable servertable;
    Tcl_DString   servers;
    const char   *defaultServer;

    /*
     * The following table holds config section sets from
     * the configuration file.
     */

    Tcl_HashTable sections;

    /*
     * The following struct maintains server state.
     */

    struct {
        Ns_Mutex lock;
        Ns_Cond cond;
        int pipefd[2];
        bool started;
        bool stopping;
    } state;

    struct {
        Ns_Time maxelapsed;
        int jobsperthread;
        int threads;
    } sched;

#ifdef _WIN32
    struct {
        bool checkexit;
    } exec;
#endif

    struct {
        const char *sharedlibrary;
        const char *version;
        bool        lockoninit;
    } tcl;

    struct {
        Ns_Time timeout;
        Ns_Time logminduration;
        int     jobsperthread;
    } job;

    struct {
        const char *trustedservers;
        bool skipnonpublic;
        bool enabled;
    } reverseproxymode;

    /*
     * This maintains the number of task queues
     * allocated for the [ns_http] command.
     */

    struct {
        int numqueues;
        Ns_TaskQueue **queues;
    } tclhttptasks;
};

NS_EXTERN struct nsconf nsconf;

/*
 * The following structure tracks a memory-mapped file
 * in a platform-neutral way.
 */

typedef struct FileMap {
    void  *addr;           /* Mapped to this virtual address */
    size_t size;                /* Size of the mapped region */
#ifndef _WIN32
    int handle;                 /* OS handle of the opened/mapped file */
#else
    HANDLE handle;              /* OS handle of the opened/mapped file */
    void *mapobj;               /* Mapping object (Win32 only) */
#endif
} FileMap;

/*
 * The following structure maintains a queue of sockets for
 * each writer or spooler thread
 */

typedef struct SpoolerQueue {
    struct SpoolerQueue *nextPtr;
    void                *sockPtr;     /* List of submitted socket structures */
    void                *curPtr;      /* List of processed socket structures */
    NS_SOCKET            pipe[2];     /* Trigger to wakeup WriterThread/SpoolerThread */
    Ns_Mutex             lock;        /* Lock around spooled list */
    Ns_Cond              cond;        /* Cond for stopped flag */
    Ns_AtomicUint32      wakePending; /* Driver writer hint: submissions or shutdown */
    Ns_Thread            thread;      /* Running WriterThread/Spoolerthread */
    int                  id;          /* Queue id */
    int                  queuesize;   /* Number of active sockets in the queue */
    const char          *threadName;  /* Name of the thread working on this queue */
    bool                 stopped;     /* Flag to indicate thread stopped */
    bool                 shutdown;    /* Flag to indicate shutdown */
} SpoolerQueue;


/*
 * The following structure maintains an ADP call frame.
 */

typedef struct AdpFrame {
    struct AdpFrame   *prevPtr;
    time_t             mtime;
    off_t              size;
    Tcl_Obj          *ident;
    Tcl_Obj    *const*objv;
    char              *savecwd;
    const char        *file;
    Tcl_DString        cwdbuf;
    Tcl_DString       *outputPtr;
    unsigned int       flags;
    unsigned short     line;
    unsigned short     objc;
} AdpFrame;

/*
 * ADP tag set.
 *
 * Named tag sets contain an independent table of registered ADP tags and
 * may optionally fall back to another tag table.  The built-in "default"
 * tag set is represented by the existing server-wide adp.tags table and is
 * therefore not stored as an AdpTagSet instance.
 */
typedef struct AdpTagSet {
    const char       *name;
    Tcl_HashTable     tags;
    Tcl_HashTable    *fallbackTagTablePtr;
} AdpTagSet;

/*
 * The following structure defines blocks of ADP.  The
 * len pointer is an array of ints with positive values
 * indicating text to copy and negative values indicating
 * scripts to evaluate.  The text and script chars are
 * packed together without null char separators starting
 * at base.  The len data is stored at the end of the
 * text dstring when parsing is complete.
 */

typedef struct AdpCode {
    int         nblocks;
    int         nscripts;
    TCL_SIZE_T *len;
    int        *line;
    Tcl_DString text;
} AdpCode;

/*
 * Dynamic list structures. These are an alternative to e.g. double linked
 * lists, but are more local in memory pages and are therefore better for
 * cache hits.
 */
typedef struct Ns_DList {
    void   **data;
    size_t   size;
    size_t   avail;
    void    *static_data[30];
    Ns_FreeProc *freeProc;
} Ns_DList;

/*
 * Structure for connection channels for the [ns_connchan]
 * family of commands.
 */
typedef struct {
    const char      *channelName;
    char             peer[NS_IPADDR_SIZE];  /* Client peer address */
    size_t           rBytes;
    size_t           wBytes;
    bool             binary;
    Ns_Time          startTime;
    struct Sock     *sockPtr;
    Ns_Time          recvTimeout;
    Ns_Time          sendTimeout;
    const char      *clientData;
    struct Callback *cbPtr;
    bool             listener;              /* Socket owned by listen callback teardown. */
    Tcl_DString     *sendBuffer;              /* For unsent bytes in "ns_connchan write -buffered" */
    Tcl_DString     *secondarySendBuffer;     /* For unsent bytes while we have rejected data */
    Tcl_DString     *frameBuffer;             /* Buffer of for a single WebSocket frame */
    Tcl_DString     *fragmentsBuffer;         /* Buffer for multiple WebSocket segments */
    int              fragmentsOpcode;         /* Opcode of the first WebSocket segment */
    int              debugLevel;              /* Debug level (1 log statements, > 1 extra log files) */
    bool             frameNeedsData;          /* Indicator, if additional reads are required */
    bool             requireStableSendBuffer; /* Retransmits for OpenSSL are required to have the same base address and length */
    int              statusCode;              /* Response status; valid while outputHeaders is non-NULL */
    Ns_Set          *outputHeaders;           /* Owned -autoheaders snapshot; NULL when absent or submitted */
    double           httpVersion;             /* Version for encoding outputHeaders; ignored when inapplicable */
    NS_SOCKET        debugFD;
} NsConnChan;


/*
 * The following structure defines the entire request
 * including HTTP request line, headers, and content.
 */

typedef struct Request {
    struct Request *nextPtr;     /* Next on free list */
    Ns_Request request;          /* Parsed request structure */
    Ns_Set *headers;             /* Input headers */
    Ns_Set *auth;                /* Auth user/password and parameters */
    unsigned short port;         /* Client peer port */

    /*
     * The following pointers are used to access the
     * buffer contents after the read-ahead is complete.
     */

    char *next;                 /* Next read offset */
    char *content;              /* Start of content */
    size_t length;              /* Length of content */
    size_t contentLength;       /* Provided content length */
    size_t avail;               /* Bytes avail in buffer */

    /*
     * The following block is for chunked encodings
     */
    size_t expectedLength;      /* Provided expected length */
    size_t chunkStartOff;       /* Offset pointing to start of chunk to be parsed */
    size_t chunkWriteOff;       /* Offset pointing to position were to write chunk */

    /*
     * The following offsets are used to manage
     * the buffer read-ahead process.
     */

    size_t woff;                  /* Next write buffer offset */
    size_t roff;                  /* Next read buffer offset */
    size_t coff;                  /* Content buffer offset */
    size_t leftover;              /* Leftover bytes from earlier requests */
    Tcl_DString buffer;           /* Request and content buffer */
    const char *parseError;        /* Static request rejection diagnostic */
    size_t overlongLineLength;    /* Length of the last line exceeding maxline */
    char   savedChar;             /* Character potentially clobbered by null character */
    bool   preHttp10;             /* Parsed without HTTP/1.x headers */

} Request;

/*
 * The following structure maintains data for each instance of
 * a driver initialized with Ns_DriverInit.
 */

typedef struct {
    Ns_Mutex lock;                      /* Lock around spooler queue */
    SpoolerQueue *firstPtr;             /* Spooler thread queue */
    SpoolerQueue *curPtr;               /* Current spooler thread */
    int threads;                        /* Number of spooler threads to run */
    struct {
        Ns_AtomicUint32 queued;   /* Sockets queued for a spooler thread but not yet active. */
        Ns_AtomicUint32 reading;  /* Sockets currently on spooler read lists. */
        Ns_AtomicUint32 waiting;  /* Sockets waiting for queueing into a connection pool. */
    } stats;
} DrvSpooler;

typedef struct {
    size_t              writersize;     /* Use writer thread above this size */
    size_t              bufsize;        /* Size of the output buffer */
    Ns_Mutex            lock;           /* Lock around writer queues */
    SpoolerQueue       *firstPtr;       /* List of writer threads */
    SpoolerQueue       *curPtr;         /* Current writer thread */
    int                 threads;        /* Number of writer threads to run */
    int                 rateLimit;      /* Limit transmission rate in KB/s for a writer job */
    NsWriterStreamState doStream;       /* Activate writer for HTML streaming */
    struct {
        Ns_AtomicUint32 queued;  /* Writer jobs queued but not yet active. */
        Ns_AtomicUint32 writing; /* Writer jobs currently active. */
    } stats;
} DrvWriter;

/*
 * ServerMap maintains Host header to server mappings, but is upaque for nsd.h
 */
struct ServerMap;

/*
 * Driver data structure
 */

typedef struct Driver {

    /*
     * Visible in Ns_Driver.
     */

    void        *arg;                   /* Driver callback data */
    const char  *server;                /* Virtual server name */
    const char  *type;                  /* Type of driver, e.g. "nssock" */
    const char  *moduleName;            /* Module name, e.g. "nssock1" */
    const char  *threadName;            /* Thread name, e.g. "nssock1:1" */
    const char  *location;              /* Location, e.g, "http://foo:9090" */
    const char  *address;               /* Tcl list of IP addresses to bind to */
    const char  *protocol;              /* Protocol in location, e.g, "http" */
    Ns_Time      sendwait;              /* send() I/O timeout */
    Ns_Time      recvwait;              /* recv() I/O timeout */
    size_t       bufsize;               /* Conn bufsize (0 for SSL) */
    const Ns_Set *extraHeaders;         /* Extra header fields added for every request */

    /*
     * Private to Driver.
     */

    struct Driver           *nextPtr;     /* Next in list of drivers */
    struct NsServer         *servPtr;     /* Driver virtual server */
    Ns_DriverListenProc     *listenProc;
    Ns_DriverAcceptProc     *acceptProc;
    Ns_DriverRecvProc       *recvProc;
    Ns_DriverSendProc       *sendProc;
    Ns_DriverSendFileProc   *sendFileProc; /* Optional - optimize direct file send. */
    Ns_DriverKeepProc       *keepProc;
    Ns_DriverConnInfoProc   *connInfoProc; /* Driver specific info about connection. */
    Ns_DriverClientcertInfoProc *clientcertInfoProc; /* Specific info about client certificate. */
    Ns_DriverRequestProc    *requestProc;
    Ns_DriverCloseProc      *closeProc;
    Ns_DriverClientInitProc *clientInitProc;   /* Optional - initialization of client connections */
    Ns_ThreadProc           *driverThreadProc; /* Optional - use alternate driver thread proc */
    Ns_HeadersEncodeProc    *headersEncodeProc;/* Optional - use alternate header encode proc */
    Ns_DriverSendReadyProc  *sendReadyProc;    /* Optional logical stream send readiness. */
    Ns_DriverSendCancelProc *sendCancelProc;   /* Optional cancellation of readiness wakeup. */
    Ns_DriverSendWaitProc   *sendWaitProc;     /* Optional blocking logical send wait. */

    ssize_t                              locationLength;
    const char *path;                   /* Path in the configuration namespace */
    const char *fallbackPath;           /* Optional fallback configuration section */
    const char *defserver;              /* default server, might be NULL */
    Tcl_HashTable hosts;                /* Virtual hosts mapping to server */
    const struct ServerMap *defMapPtr;  /* Default for virtual host entry */
    struct Driver *consumer;            /* Who consumes my config/state (optional) */
    struct Driver *provider;            /* Where to get config/state from (optional) */
    Ns_Time closewait;                  /* Graceful close timeout */
    Ns_Time keepwait;                   /* Keepalive timeout */
    size_t keepmaxdownloadsize;         /* When set, allow keepalive only for download requests up to this size */
    size_t keepmaxuploadsize;           /* When set, allow keepalive only for upload requests up to this size */
    Ns_Mutex lock;                      /* Lock to protect lists below. */
    NS_SOCKET listenfd[MAX_LISTEN_ADDR_PER_DRIVER];  /* Listening sockets */
    NS_POLL_NFDS_TYPE pidx[MAX_LISTEN_ADDR_PER_DRIVER]; /* poll() index */
    unsigned int opts;                  /* NS_DRIVER_* options */
    int backlog;                        /* listen() backlog */
    Tcl_WideInt maxinput;               /* Maximum request bytes to read */
    Tcl_WideInt maxupload;              /* Uploads that exceed will go into temp file without parsing */
    const char *uploadpath;             /* Path where uploaded files will be spooled */
    int maxline;                        /* Maximum request line size */
    int maxheaders;                     /* Maximum number of request headers */
    Tcl_WideInt readahead;              /* Maximum request size in memory */
    Ns_AtomicUint32 queuesize;          /* Sockets accepted but not yet released */
    int maxqueuesize;                   /* Maximum number of sockets in the queue */
    int acceptsize;                     /* Number requests to accept at once */
    int sockacceptlog;                  /* Report, when more than this sockets are received in one step */
    int driverthreads;                  /* Number of identical driver threads to be created */
    unsigned int loggingFlags;          /* Logging control flags */

    unsigned int flags;                 /* Driver state flags. */
    Ns_Time shutdownStarted;            /* Stop signal publication time, protected by lock. */
    Ns_Time shutdownDeadline;           /* Absolute deadline, protected by lock. */
    Ns_Thread thread;                   /* Thread id to join on shutdown. */
    Ns_Cond cond;                       /* Cond to signal reader threads,
                                         * driver query, startup, and shutdown. */
    NS_SOCKET trigger[2];               /* Wakeup trigger pipe. */

    struct Sock *sockPtr;               /* Free list of Sock structures */
    struct Sock *closePtr;              /* First conn ready for graceful close */

    DrvSpooler spooler;                 /* Tracks upload spooler threads */
    DrvWriter  writer;                  /* Tracks writer threads */
    Ns_Time    recvTimeout;             /* recvwait in form of Ns_Time to avoid frequent mappings */

    struct {
        Tcl_WideInt spooled;            /* Spooled incoming requests .. */
        Tcl_WideInt partial;            /* Partial operations */
        Ns_AtomicUint64 received;       /* Requests counted by driver and spooler threads */
        Tcl_WideInt errors;             /* Dropped requests due to errors */
        /*
         * Current driver-thread state. These are gauges, not cumulative counters.
         */
        size_t waiting;                 /* Sockets on the driver retry list for queueing into a pool. */
        size_t reading;                 /* Sockets on the driver's read or keepalive-wait list. */
        size_t closing;                 /* Sockets on the driver's closewait list. */
    } stats;
    Ns_DList ports;
    const char *libraryVersion;
    int sockRcvBufSize;                 /* Effective SO_RCVBUF of the first listener. */
    int sockSndBufSize;                 /* Effective SO_SNDBUF of the first listener. */
    unsigned short port;                /* Port in location */
    unsigned short port_ext;            /* Externally reachable/advertised port */
    unsigned short defport;             /* Default port */
    bool reuseport;                     /* Allow optionally multiple drivers to connect to the same port */

} Driver;


/*
 * Define, which request header fields should be extracted directly into the
 * sock structure.
 */
typedef enum {
    NS_EXTRACTED_HEADER_AUTHORIZATION =   0,
    NS_EXTRACTED_HEADER_CONTENT_LENGTH =  1,
    NS_EXTRACTED_HEADER_HOST =            2,
    NS_EXTRACTED_HEADER_EXPECT =          3,
    NS_EXTRACTED_NONE =                   4
} NsExtractedHeaderIndex;

/*
 * The following structure maintains a socket to a
 * connected client.  The socket is used to maintain state
 * during request read-ahead before connection processing
 * and keepalive after connection processing.
 */

typedef struct Sock {

    /*
     * Visible in Ns_Sock.
     */
    NS_SOCKET                  sock;
    struct Driver             *drvPtr;
    void                      *arg;        /* Driver context. */
    struct NS_SOCKADDR_STORAGE sa;         /* Actual peer address */

    /*
     * Private to Sock.
     */
    struct NS_SOCKADDR_STORAGE clientsa; /* Client addr as determined via x-forwarded-for header field */

    struct Sock        *nextPtr;
    struct NsServer    *servPtr;
    struct ConnPool    *poolPtr;

    const char         *location;
    NS_POLL_NFDS_TYPE   pidx;             /* poll() index */
    unsigned int        flags;            /* State flags used by driver */
    Ns_Time             timeout;
    Request            *reqPtr;

    Ns_Time             acceptTime;

    char               *taddr;            /* mmap-ed temporary file */
    size_t              tsize;            /* Size of mmap region */
    char               *tfile;            /* Name of regular temporary file */
    unsigned long       sendErrno;        /* Last error number in send operation (can fit OpenSSL errors) */
    unsigned long       recvErrno;        /* Last error number in read operation (can fit OpenSSL errors) */
    const char         *extractedHeaderFields[NS_EXTRACTED_NONE];
    Ns_SockState        recvSockState;    /* Results from the last recv operation */
    int                 tfd;              /* File descriptor with request contents */
    bool                keep;             /* Keep alive handling */
    bool                recvErrorReported; /* Receive callback logged this failure */
    ssize_t             sendRejected;     /* handling of SSL_ERROR_WANT_WRITE */
    void               *sendRejectedBase; /* for retransmitting in case of SSL_ERROR_WANT_WRITE */
    unsigned int        deliveryRefs;     /* Nr of delivery objects/threads that may invoke sendProc */
    size_t              sendCount;        // debugging
    void               *sls[1];           /* Slots for sls storage */

} Sock;

/*
 * The following structure maintains data from an
 * updated form file.
 */

typedef struct FormFile {
    Tcl_Obj *hdrObj;
    Tcl_Obj *offObj;
    Tcl_Obj *sizeObj;
} FormFile;

/*
 * The following structure defines per-request limits.
 */

typedef struct NsLimits {
    const char      *name;
    unsigned int     maxrun;    /* Max conns to run at once */
    unsigned int     maxwait;   /* Max conns waiting to run before being dropped */
    size_t         maxupload; /* Max data accepted */
    long             timeout;   /* Seconds allowed for conn to complete */

    Ns_Mutex         lock;      /* Lock for state and stats */

    struct {
        unsigned int nrunning;  /* Conns currently running */
        unsigned int nwaiting;  /* Conns waiting to run */
    } state;

    struct {
        unsigned int ndropped;  /* Drops due to .. */
        unsigned int noverflow; /* Max upload exceeded */
        unsigned int ntimeout;  /* Timeout exceeded */
    } stats;

} NsLimits;

/*
 * The following structure maintains state for a connection
 * being processed.
 */

typedef struct Conn {

    /*
     * Visible in an Ns_Conn:
     */

    Ns_Request request;

    Ns_Set *headers;
    Ns_Set *outputheaders;
    Ns_Set *auth;

    size_t contentLength;
    unsigned int flags;

    /*
     * Visible only in a Conn:
     */

    struct Conn *prevPtr;
    struct Conn *nextPtr;
    struct Sock *sockPtr;

    char peer[NS_IPADDR_SIZE];   /* Client peer address */
    char proxypeer[NS_IPADDR_SIZE]; /* Proxy peer address */

    NsLimits *limitsPtr; /* Per-connection limits */
    Ns_Time   timeout;   /* Absolute timeout (startTime + limit) */

    /*
     * The following are copied from sockPtr so they're valid
     * after the connection is closed (e.g., within traces).
     */

    const char *server;
    const char *location;
    char *clientData;

    struct Request  *reqPtr;
    struct ConnPool *poolPtr;
    struct Driver   *drvPtr;

    uintptr_t id;
    char idstr[TCL_INTEGER_SPACE + 4];
    uintptr_t logThreadId;

    Ns_Time acceptTime;          /* timestamp, when the request was accepted */
    Ns_Time requestQueueTime;    /* timestamp, when the request was queued */
    Ns_Time requestDequeueTime;  /* timestamp, when the request was dequeued */
    Ns_Time filterDoneTime;      /* timestamp, after filters */
    Ns_AtomicUint64 activeRunStart; /* handler start in microseconds, or zero */
    Ns_AtomicUint64 activeWorkEnd;  /* end of filter/handler work, or zero */
    Ns_Time runDoneTime;         /* timestamp, after running main connection task */

    Ns_Time acceptTimeSpan;
    Ns_Time queueTimeSpan;
    Ns_Time filterTimeSpan;
    Ns_Time runTimeSpan;

    struct NsInterp *itPtr;
    struct stat fileInfo;
    struct FileMap fmap;

    Tcl_Encoding outputEncoding;
    Tcl_Encoding urlEncoding;

    size_t nContentSent;
    bool peerAborted;        /* client went away while sending, see Ns_ConnClose */
    ssize_t responseLength;  /* -1 for: not specified */
    int responseStatus;
    int recursionCount;
    int keep;                /* bool or -1 if undefined */

    int fd;
    NsWriterSock *strWriter;
    int rateLimit;          /* -1 undefined, 0 unlimited, otherwise KB/s */

    Ns_CompressStream cStream;
    int requestCompress;
    int compress;

    Ns_AtomicUint32 state;  /* Request lifecycle state */

    Ns_Set *query;
    Ns_Set *formData;

    Ns_UrlSpaceMatchInfo matchInfo;
    Tcl_HashTable files;
    void *cls[NS_CONN_MAXCLS];

} Conn;


/*
 * The following structure is allocated for each connection thread.
 * The connPtr member is used for connecting threads with the request
 * info. The states if a conn thread are defined via enumeration.
 */
typedef enum {
    connThread_free,
    connThread_initial,
    connThread_warmup,
    connThread_ready,
    connThread_assigned,
    connThread_idle,
    connThread_busy,
    connThread_dead
} ConnThreadState;

typedef struct ConnThreadArg {
    struct ConnPool      *poolPtr;
    struct Conn          *connPtr;
    Ns_Cond               cond;        /* Cond for signaling this conn thread */
    Ns_Mutex              lock;
    struct ConnThreadArg *nextPtr;     /* used for the conn thread queue */
    Ns_AtomicUint32       state;
} ConnThreadArg;

/*
 * The following structure maintains a connection thread pool.
 */

typedef struct ConnPool {
    const char *pool;
    struct ConnPool *nextPtr;
    struct NsServer *servPtr;
    Ns_DList         inuse; /* Connections assigned to threads, protected by tqueue.lock.  */

    /*
     * The following struct maintains the active and waiting connection
     * queues, the free conn list, the next conn id, and the number
     * of waiting connects.
     */

    struct {
        Conn *freePtr;
        int maxconns;

        struct {
            Conn           *firstPtr;
            Conn           *lastPtr;
            Ns_AtomicUint32 num;
            uint32_t        peak;   /* Protected by wqueue.lock. */
        } wait;

        Ns_Cond  cond;
        Ns_Mutex lock;
        Ns_Time  retryafter;
        Ns_Time  fullNoticeTime;
        uint64_t fullNoticeSuppressed;
        Ns_Time  fullCaptureTime;
        uint64_t fullCaptureSuppressed;
        uint64_t fullCaptureSkipped;
        int      fullCaptureWaiting;
        bool     fullCaptureEnabled;
        bool     fullTimingEnabled;
        int64_t  fullTimingStartUs;
        unsigned int fullTimingCount;
        int      lowwatermark;
        int      highwatermark;
        bool     rejectoverrun;
    } wqueue;

    /*
     * The following struct maintains the state of the threads.  Min and max
     * threads are determined at startup and then NsQueueConn ensures the
     * current number of threads remains within that range with individual
     * threads waiting no more than the timeout for a connection to
     * arrive.  The number of idle threads is maintained for the benefit of
     * the ns_server command.
     */

    struct {
        Ns_Mutex  lock;
        Ns_Time   timeout;
        uintptr_t nextid;
        int       min;
        int       max;
        int       current;
        int       idle;
        int       connsperthread;
        int       creating;
        int       retiring; /* Idle departures reserved but still counted in current. */
    } threads;

    /*
     * The following struct maintains the state of the thread
     * connection queue.  "nextPtr" points to the next available
     * connection thread, "args" keeps the array of all configured
     * connection structs, and "lock" is used for locking this queue.
     */

    struct {
        ConnThreadArg *nextPtr;
        ConnThreadArg *args;
        Ns_Mutex       lock;
    } tqueue;

    /*
     * Track "statistics" such as counts or aggregated times.
     */

    struct {
        unsigned long processed;
        unsigned long spool;
        unsigned long queued;
        unsigned long dropped;
        unsigned long connthreads;
        Ns_Time acceptTime;          /* cumulated accept times */
        Ns_Time queueTime;           /* cumulated queue times */
        Ns_Time filterTime;          /* cumulated file times */
        Ns_Time runTime;             /* cumulated run times */
        Ns_Time traceTime;           /* cumulated trace times */
    } stats;

    struct {
        int defaultConnectionLimit;  /* default rate limit for single connections */
        int poolLimit;               /* rate limit for pool */
        int currentRate;             /* actual rate tor pool */
        Ns_AtomicUint64 bytesSent;
        Ns_Mutex lock;
        Ns_DList writerRates;
    } rate;

} ConnPool;

/*
 * The following structure is allocated for each virtual server.
 */

typedef struct NsServer {

    const char *server;

    /*
     * The following struct maintains the connection pool(s).
     */

    struct {
        Ns_Mutex lock;
        uintptr_t nextconnid;
        ConnPool *firstPtr;
        ConnPool *defaultPtr;
        Ns_Thread joinThread;
        Ns_AtomicUint32 shutdown;
    } pools;

    /*
     * The following struct maintains various server options.
     */

    struct {
        const char *realm;
        const Ns_Set *extraHeaders;
        const char *noticeADP;
        int  errorminsize;
        bool flushcontent;
        bool modsince;
        bool stealthmode;
        bool noticedetail;
        bool h3enabled;
        const char *serverdir;  /* Root for "logdir" and "pagedir" */
        const char *logDir;
        Ns_RWLock rwlock;
    } opts;

    /*
     * Encoding defaults for the server
     */

    struct {

        const char    *urlCharset;
        Tcl_Encoding   urlEncoding;

        const char    *formFallbackCharset;

        const char    *outputCharset;
        Tcl_Encoding   outputEncoding;

    } encoding;

    struct {
        const char *pagedir;    /* Path to public pages */
#ifdef NS_WITH_DEPRECATED
        const char *pageroot;   /* Absolute path to public pages */
#endif
        const char **dirv;
        const char *dirproc;
        const char *diradp;
        Ns_UrlToFileProc *url2file;
        TCL_SIZE_T dirc;
    } fastpath;

    /*
     * The following struct maintains virtual host config.
     */

    struct {
        unsigned int         opts; /* NSD_STRIP_WWW | NSD_STRIP_PORT */
        int                  hosthashlevel;
        const char          *hostprefix;
        Ns_ServerRootProc   *serverRootProc;
        void                *serverRootArg;
        Ns_ConnLocationProc *connLocationProc;
        Ns_TclCallback      *connLocationArg;
#ifdef NS_WITH_DEPRECATED
        Ns_LocationProc     *locationProc; /* Deprecated */
#endif
        Tcl_HashTable        logfileTable;
        Ns_Mutex             logMutex;
        bool                 enabled;
    } vhost;

    /*
     * The following struct maintains request tables.
     */

    struct {
        Ns_AuthorizeRequestProc *authProc;
        struct RequestAuth *firstRequestAuthPtr;
        struct UserAuth *firstUserAuthPtr;
        Tcl_HashTable redirect;
        Tcl_HashTable proxy;
        Ns_Mutex plock;
        Ns_RWLock rwlock;
    } request;

    /*
     * The following struct maintains filters and traces.
     */

    struct {
        struct Filter *firstFilterPtr;
        struct Trace *firstTracePtr;
        struct Trace *firstCleanupPtr;
        union {
            Ns_RWLock rwlock;
            Ns_Mutex mlock;
        } lock;
        bool rwlocks;
    } filter;

    /*
     * The following array maintains url-specific data.
     */

    struct {
        struct Junction *junction[MAX_URLSPACES];
        Ns_Mutex lock;
        Ns_RWLock idlocks[MAX_URLSPACES];
    } urlspace;

    /*
     * The following struct maintains the core Tcl config.
     */

    struct {
        const char       *library;
        struct TclTrace  *firstTracePtr;
        struct TclTrace  *lastTracePtr;
        Tcl_Obj          *initfile;
        Ns_RWLock         lock;
        const char       *script;
        TCL_SIZE_T        length;
        int               epoch;
        Tcl_DString       modules;
        Tcl_HashTable     runTable;
        const char      **errorLogHeaders;
        Tcl_HashTable     caches;
        Ns_RWLock         cachelock;
        uintptr_t         transactionEpoch;

        /*
         * The following tracks synchronization
         * objects which are looked up by name.
         */
        struct {
            Ns_Mutex      lock;
            Tcl_HashTable mutexTable, csTable, semaTable, condTable, rwTable;
            unsigned int  mutexId, csId, semaId, condId, rwId;
        } synch;

    } tcl;

    /*
     * The following struct maintains ADP config,
     * registered tags, and read-only page text.
     */
    /*
     * The following struct maintains ADP config,
     * registered tags, and read-only page text.
     */

    struct {
        unsigned int flags;
        int tracesize;
        size_t bufsize;
        size_t cachesize;

        const char *errorpage;
        const char *startpage;
        const char *debuginit;
        const char *defaultExtension;

        Ns_Cond pagecond;
        Ns_Mutex pagelock;
        Tcl_HashTable pages;
        Ns_RWLock taglock;
        Tcl_HashTable tags;
        Tcl_HashTable tagsets;
    } adp;

    struct {
        int  level;     /* 1-9 */
        int  minsize;   /* min size of response to compress, in bytes */
        bool enable;    /* on/off */
        bool preinit;   /* initialize the compression stream buffers in advance */
        NsCompressStatePolicy statePolicy;    /* state lifetime after a request */
    } compress;

    /*
     * The following struct maintains the arrays
     * for the nsv commands.
     */

    struct {
        struct Bucket *buckets;
        int nbuckets;
        bool rwlocks;
    } nsv;

    /*
     * The following struct maintains detached Tcl
     * channels for the benefit of the ns_chan command.
     */

    struct {
        Ns_Mutex lock;
        Tcl_HashTable table;
    } chans;

    /*
     * The following struct maintains detached Tcl
     * channels for the benefit of the ns_connchan command.
     */

    struct {
        Ns_RWLock lock;
        //Ns_Mutex wlock;
        Tcl_HashTable table;
    } connchans;

    struct {
        Ns_Mutex lock;
        const char *logFileName;
        const char *logRollfmt;
        TCL_SIZE_T logMaxbackup;
        Ns_Time    keepaliveTimeout;
        Ns_Time    defaultTimeout;
        const char *caFile;
        const char *caPath;
        const char *invalidCaPath;
        int  fd;
        bool logging;
        bool validateCertificates;
        int verbose_mode;
        int verify_depth;
        int always_continue;
        Ns_DList validationExceptions;
    } httpclient;

    Tcl_HashTable hosts;
} NsServer;

typedef Ns_ReturnCode (*NsHashValueProc)(void *hashValue, const void *ctx);
typedef Ns_ReturnCode (*NsHashKeyValueProc)(const void *hashKey, void *hashValue, const void *ctx);

NS_EXTERN Ns_ReturnCode NsForeachHashValue(Tcl_HashTable *tablePtr, NsHashValueProc fn, const void *ctx)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN Ns_ReturnCode NsForeachHashKeyValue(Tcl_HashTable *tablePtr, NsHashKeyValueProc fn, const void *ctx)
    NS_GNUC_NONNULL(1,2);

/*
 * The following structure is allocated for each interp.
 */

typedef struct NsInterp {

    Tcl_Interp *interp;
    NsServer   *servPtr;
    int         epoch;         /* Run the update script if != to server epoch */
    int         refcnt;        /* Counts recursive allocations of cached interp */

    /*
     * The following pointer maintains the first in
     * a FIFO list of callbacks to invoke at interp
     * de-allocate time.
     */

    struct Defer *firstDeferPtr;

    /*
     * The following pointer maintains the first in
     * a LIFO list of scripts to evaluate when a
     * connection closes.
     */

    struct AtClose *firstAtClosePtr;

    /*
     * The following pointer and struct maintain state for
     * the active connection, if any, and support the ns_conn
     * command.
     */

    Ns_Conn *conn;

    struct {
        unsigned int  flags;
        char auth[NS_SET_SIZE];
        char form[NS_SET_SIZE];
        char hdrs[NS_SET_SIZE];
        char outhdrs[NS_SET_SIZE];
    } nsconn;

    /*
     * The following struct maintains per-interp ADP
     * context including the private pages cache.
     */

    struct adp {
        size_t            bufsize;
        unsigned int      flags;
        AdpResult         exception;
        int               refresh;
        int               errorLevel;
        int               debugLevel;
        int               debugInit;
        const char       *debugFile;
        Ns_Cache         *cache;
        const char       *cwd;
        struct AdpFrame  *framePtr;
        Ns_Conn          *conn;
        Tcl_Channel       chan;
        Tcl_DString       output;
        int               depth;
        AdpTagSet        *effectiveTagSetPtr;
    } adp;

    /*
     * The following table maintains private Ns_Set's
     * entered into this interp.
     */

    Tcl_HashTable sets;

    /*
     * The following table maintains shared channels
     * register with the ns_chan command.
     */

    Tcl_HashTable chans;

    /*
     * The following table maintains the Tcl HTTP requests.
     */
    Tcl_HashTable httpRequests;

    Ns_CacheTransactionStack cacheTransactionStack;

    Ns_TclTraceType currentTrace;
    bool deleteInterp;  /* Interp should be deleted on next deallocation */

} NsInterp;

/*
 * Write queue structure
 */
NS_EXTERN Ns_ReturnCode NsWriterQueue(
    Ns_Conn *conn,
    size_t nsend,
    Tcl_Channel chan,
    FILE *fp,
    int fd,
    struct iovec *bufs,
    int nbufs,
    const Ns_FileVec *filebufs,
    TCL_SIZE_T nfilebufs,
    bool everysize
) NS_GNUC_NONNULL(1);


/*
 * Structures handling HTTP tasks
 */

struct _NsHttpChunk;

typedef struct {
    Ns_Task           *task;             /* Task handle */
    NS_SOCKET          sock;             /* socket to the remote peer */
    int                status;           /* HTTP response status */
    const char        *method;           /* request method */
    const char        *url;              /* request URL */
    const char        *error;            /* holds error string */
    Ns_SockState       errorSockState;   /* holds the last sock state in an error condition */
    const char        *host;             /* hostname for persistent connections */
    char              *next;             /* write buffer */
    size_t             requestLength;    /* size of the complete request */
    size_t             responseLength;   /* content-length of the response */
    size_t             requestHeaderSize;  /* size of the request header */
    TCL_SIZE_T         responseHeaderSize; /* size of response header */
    size_t             sent;             /* total amount of data sent */
    size_t             received;         /* total amount data received */
    size_t             sendBodySize;     /* amount of request body sent */
    size_t             responseBodySize; /* amount of response body received */
    size_t             responseSize;     /* amount of response body received */
    Ns_Set            *responseHeaders;  /* ns_set for response headers */
    Tcl_WideInt        spoolLimit;       /* spool content above this limit */
    Tcl_WideInt        maxresponse;      /* maximum size to be allowed in a response */
    int                spoolFd;          /* fd of spool file */
    unsigned short     port;
    char              *spoolFileName;    /* filename of the spool file */
    Tcl_Channel        spoolChan;        /* channel where to spool */
    const char        *outputChanName;   /* name of the output channel for introspection */
    Ns_Mutex           lock;             /* sync with task thread */
    unsigned int       flags;            /* */
    Ns_CompressStream *compress;         /* flag, toggle content decompression */
    Ns_Time           *timeout;          /* interval to wait for connect/data */
    Ns_Time            stime;            /* wall-clock task starting time */
    Ns_Time            etime;            /* wall-clock task ending time */
    Ns_Time            keepAliveTimeout; /* timeout for keep-alive */
    bool               sendSpoolMode;    /* flag, spool from file/channel */
    bool               recvSpoolMode;    /* flag, spool to file/channel */
    int                bodyFileFd;       /* fd of the file to read the body */
    Tcl_Channel        bodyChan;         /* channel to read the body */
    size_t             bodySize;         /* size of the body to read */
    Ns_SockState       finalSockState;   /* state of the socket at completion */
    Tcl_Obj           *infoObj;          /* ancillary attr/value info */
    char              *doneCallback;     /* Tcl script run at task completion */
#ifdef NS_TCLHTTP_CALLBACK_AS_STRING
    const char        *responseHeaderCallback; /* Tcl script run when response headers were received */
    const char        *responseDataCallback;   /* Tcl script run when response data block is received */
    TCL_SIZE_T         responseHeaderCallbackLength;
    TCL_SIZE_T         responseDataCallbackLength;
#else
    Tcl_Obj           *responseHeaderCallback; /* Tcl script run when response headers were received */
    Tcl_Obj           *responseDataCallback;   /* Tcl script run when response data block is received */
#endif
    Tcl_Interp        *interp;           /* Tcl Interpreter when running in the caller's thread */
    NsServer          *servPtr;          /* Server for doneCallback */
    NS_TLS_SSL_CTX    *ctx;              /* SSL context handle */
    NS_TLS_SSL        *ssl;              /* SSL connection handle */
    const char        *tlsConfig;        /* TLS identity and policy cache key */
    size_t             pos;              /* needed only for HttpCancel() */
    Tcl_DString        ds;               /* for assembling request string */
    struct _NsHttpChunk *chunk;          /* for parsing chunked encodings */
    //Ns_Mutex           lock;
} NsHttpTask;

/*
 * Callback for the Http chunked-encoding parse state machine
 */
typedef int NsHttpParseProc(NsHttpTask*, const char**, size_t*);

typedef struct _NsHttpChunk {
    size_t             length;           /* Length of the chunk */
    size_t             got;              /* Received so many chunk bytes */
    Tcl_DString        ds;               /* For various parsing purposes */
    int                callx;            /* Next state-machine parser */
    NsHttpParseProc  **parsers;          /* Array of chunked encoding parsers */
} NsHttpChunk;


/*
 * Flags controlling how we handle received content
 */
#define NS_HTTP_FLAG_DECOMPRESS    (1u<<0)
#define NS_HTTP_FLAG_GZIP_ENCODING (1u<<1)
#define NS_HTTP_FLAG_CHUNKED       (1u<<2)
#define NS_HTTP_FLAG_CHUNKED_END   (1u<<3)
#define NS_HTTP_FLAG_BINARY        (1u<<4)
#define NS_HTTP_FLAG_EMPTY         (1u<<5)
#define NS_HTTP_KEEPALIVE          (1u<<6)
#define NS_HTTP_VERSION_1_1        (1u<<7)
#define NS_HTTP_STREAMING          (1u<<8)
#define NS_HTTP_CONNCHAN           (1u<<9)
#define NS_HTTP_HEADERS_PENDING    (1u<<10)
#define NS_HTTP_PARTIAL_RESULTS    (1u<<11)
#define NS_HTTP_OUTPUT_ERROR       (1u<<12)
#define NS_HTTP_CANCELLED          (1u<<13)

/*
 * Definition of validity exceptions for accepting invalid peer certificates
 * (ns_http, ns_connchan)
 */
#define NS_MAX_VALIDITY_ERRORS_PER_RULE 10
#define NS_X509_V_ERR_MATCH_ALL 255
#define NS_CERT_TRUST_ALL_IPS 0x01
typedef struct {
    struct NS_SOCKADDR_STORAGE ip;
    struct NS_SOCKADDR_STORAGE mask;
    long          flags;
    unsigned int  accept[NS_MAX_VALIDITY_ERRORS_PER_RULE];
} NsCertValidationException_t;


#define NS_HTTP_FLAG_GUNZIP (NS_HTTP_FLAG_DECOMPRESS|NS_HTTP_FLAG_GZIP_ENCODING)

NS_EXTERN const Tcl_ObjType *NS_intTypePtr;

/*
 * Tcl object and string commands.
 */

NS_EXTERN TCL_OBJCMDPROC_T
    NsTclAbsoluteUrlObjCmd,
    NsTclAdpAbortObjCmd,
    NsTclAdpAppendObjCmd,
    NsTclAdpArgcObjCmd,
    NsTclAdpArgvObjCmd,
    NsTclAdpBindArgsObjCmd,
    NsTclAdpBreakObjCmd,
    NsTclAdpCloseObjCmd,
    NsTclAdpCtlObjCmd,
    NsTclAdpDebugObjCmd,
    NsTclAdpDirObjCmd,
    NsTclAdpDumpObjCmd,
    NsTclAdpEvalObjCmd,
    NsTclAdpExceptionObjCmd,
    NsTclAdpFlushObjCmd,
    NsTclAdpIdentObjCmd,
    NsTclAdpIncludeObjCmd,
    NsTclAdpInfoObjCmd,
    NsTclAdpMimeTypeObjCmd,
    NsTclAdpParseObjCmd,
    NsTclAdpPutsObjCmd,
    NsTclAdpRegisterAdpObjCmd,
    NsTclAdpRegisterAdptagObjCmd,
    NsTclAdpRegisterProcObjCmd,
    NsTclAdpRegisterScriptObjCmd,
    NsTclAdpRegisterTagObjCmd,
    NsTclAdpReturnObjCmd,
    NsTclAdpSafeEvalObjCmd,
    NsTclAdpStatsObjCmd,
    NsTclAdpTagSetObjCmd,
    NsTclAdpTellObjCmd,
    NsTclAdpTruncObjCmd,
    NsTclAfterObjCmd,
    NsTclAsyncLogfileObjCmd,
    NsTclAtCloseObjCmd,
    NsTclAtExitObjCmd,
    NsTclAtPreStartupObjCmd,
    NsTclAtShutdownObjCmd,
    NsTclAtSignalObjCmd,
    NsTclAtStartupObjCmd,
    NsTclAuthObjCmd,
    NsTclBase64DecodeObjCmd,
    NsTclBase64EncodeObjCmd,
    NsTclBase64UrlDecodeObjCmd,
    NsTclBase64UrlEncodeObjCmd,
    NsTclBaseUnitObjCmd,
    NsTclCacheAppendObjCmd,
    NsTclCacheConfigureObjCmd,
    NsTclCacheCreateObjCmd,
    NsTclCacheEvalObjCmd,
    NsTclCacheExistsObjCmd,
    NsTclCacheFlushObjCmd,
    NsTclCacheGetObjCmd,
    NsTclCacheIncrObjCmd,
    NsTclCacheKeysObjCmd,
    NsTclCacheLappendObjCmd,
    NsTclCacheNamesObjCmd,
    NsTclCacheStatsObjCmd,
    NsTclCacheTransactionBeginObjCmd,
    NsTclCacheTransactionCommitObjCmd,
    NsTclCacheTransactionRollbackObjCmd,
    NsTclCancelObjCmd,
    NsTclCborObjCmd,
    NsTclCertCtlObjCmd,
    NsTclChanObjCmd,
    NsTclCharsetsObjCmd,
    NsTclCondObjCmd,
    NsTclConfigObjCmd,
    NsTclConfigSectionObjCmd,
    NsTclConfigSectionsObjCmd,
    NsTclConnChanObjCmd,
    NsTclConnObjCmd,
    NsTclConnSendFpObjCmd,
    NsTclCrashObjCmd,
    NsTclCritSecObjCmd,
    NsTclCryptObjCmd,
    NsTclCryptoAeadDecryptObjCmd,
    NsTclCryptoAeadEncryptObjCmd,
    NsTclCryptoAgreementObjCmd,
    NsTclCryptoArgon2ObjCmd,
    NsTclCryptoEckeyObjCmd,
    NsTclCryptoHmacObjCmd,
    NsTclCryptoKemObjCmd,
    NsTclCryptoKeyObjCmd,
    NsTclCryptoMdObjCmd,
    NsTclCryptoPbkdf2hmacObjCmd,
    NsTclCryptoRandomBytesObjCmd,
    NsTclCryptoScryptObjCmd,
    NsTclCryptoSignatureObjCmd,
    NsTclCryptoUUIDObjCmd,
    NsTclDeleteCookieObjCmd,
    NsTclDriverObjCmd,
    NsTclEncodingForCharsetObjCmd,
    NsTclEnvObjCmd,
    NsTclFSeekCharsObjCmd,
    NsTclFTruncateObjCmd,
    NsTclFastPathCacheStatsObjCmd,
    NsTclFileStatObjCmd,
    NsTclGetAddrObjCmd,
    NsTclGetCookieObjCmd,
    NsTclGetCsvObjCmd,
    NsTclGetHostObjCmd,
    NsTclGetLimitsObjCmd,
    NsTclGetUrlObjCmd,
    NsTclGifSizeObjCmd,
    NsTclGmTimeObjCmd,
    NsTclGuessTypeObjCmd,
    NsTclHashObjCmd,
    NsTclHashPathObjCmd,
    NsTclHeadersObjCmd,
    NsTclHrefsObjCmd,
    NsTclHttpObjCmd,
    NsTclHttpTimeObjCmd,
    NsTclICtlObjCmd,
    NsTclImgMimeObjCmd,
    NsTclImgSizeObjCmd,
    NsTclImgTypeObjCmd,
    NsTclInfoObjCmd,
    NsTclInternalRedirectObjCmd,
    NsTclIpObjCmd,
    NsTclJobObjCmd,
    NsTclJpegSizeObjCmd,
    NsTclJsonObjCmd,
    NsTclKillObjCmd,
    NsTclLibraryObjCmd,
    NsTclListLimitsObjCmd,
    NsTclLocalTimeObjCmd,
    NsTclLocationProcObjCmd,
    NsTclLogCtlObjCmd,
    NsTclLogObjCmd,
    NsTclLogRollObjCmd,
    NsTclMD5ObjCmd,
    NsTclMkTempObjCmd,
    NsTclMkdTempObjCmd,
    NsTclModuleInfoObjCmd,
    NsTclModuleLoadObjCmd,
    NsTclModulePathObjCmd,
    NsTclMutexObjCmd,
    NsTclNormalizePathObjCmd,
    NsTclNsvAppendObjCmd,
    NsTclNsvArrayObjCmd,
    NsTclNsvBucketObjCmd,
    NsTclNsvDictObjCmd,
    NsTclNsvExistsObjCmd,
    NsTclNsvGetObjCmd,
    NsTclNsvIncrObjCmd,
    NsTclNsvLappendObjCmd,
    NsTclNsvNamesObjCmd,
    NsTclNsvSetObjCmd,
    NsTclNsvUnsetObjCmd,
    NsTclPagePathObjCmd,
    NsTclParseArgsObjCmd,
    NsTclParseFieldvalue,
    NsTclParseHeaderObjCmd,
    NsTclParseHostportObjCmd,
    NsTclParseHttpTimeObjCmd,
    NsTclParseMessageObjCmd,
    NsTclParseQueryObjCmd,
    NsTclParseUrlObjCmd,
    NsTclPauseObjCmd,
    NsTclPercentDecodeObjCmd,
    NsTclPercentEncodeObjCmd,
    NsTclPngSizeObjCmd,
    NsTclProgressObjCmd,
    NsTclPurgeFilesObjCmd,
    NsTclQuoteHtmlObjCmd,
    NsTclRWLockObjCmd,
    NsTclRandObjCmd,
    NsTclReflowTextObjCmd,
    NsTclRegisterAdpObjCmd,
    NsTclRegisterAuthObjCmd,
    NsTclRegisterFastPathObjCmd,
    NsTclRegisterFastUrl2FileObjCmd,
    NsTclRegisterFilterObjCmd,
    NsTclRegisterLimitsObjCmd,
    NsTclRegisterProcObjCmd,
    NsTclRegisterProxyObjCmd,
    NsTclRegisterTclObjCmd,
    NsTclRegisterTraceObjCmd,
    NsTclRegisterUrl2FileObjCmd,
    NsTclRequestAuthorizeObjCmd,
    NsTclRespondObjCmd,
    NsTclResumeObjCmd,
    NsTclReturnBadRequestObjCmd,
    NsTclReturnErrorObjCmd,
    NsTclReturnFileObjCmd,
    NsTclReturnForbiddenObjCmd,
    NsTclReturnFpObjCmd,
    NsTclReturnMovedObjCmd,
    NsTclReturnNotFoundObjCmd,
    NsTclReturnNoticeObjCmd,
    NsTclReturnObjCmd,
    NsTclReturnRedirectObjCmd,
    NsTclReturnTooLargeObjCmd,
    NsTclReturnUnauthorizedObjCmd,
    NsTclReturnUnavailableObjCmd,
    NsTclRlimitObjCmd,
    NsTclRollFileObjCmd,
    NsTclRunOnceObjCmd,
    NsTclSHA1ObjCmd,
    NsTclSchedDailyObjCmd,
    NsTclSchedObjCmd,
    NsTclSchedWeeklyObjCmd,
    NsTclSelectObjCmd,
    NsTclSemaObjCmd,
    NsTclServerObjCmd,
    NsTclServerPathObjCmd,
    NsTclServerRootProcObjCmd,
    NsTclSetCookieObjCmd,
    NsTclSetGroupObjCmd,
    NsTclSetLimitsObjCmd,
    NsTclSetObjCmd,
    NsTclSetUserObjCmd,
    NsTclShortcutFilterObjCmd,
    NsTclShutdownObjCmd,
    NsTclSleepObjCmd,
    NsTclSlsObjCmd,
    NsTclSockAcceptObjCmd,
    NsTclSockCallbackObjCmd,
    NsTclSockCheckObjCmd,
    NsTclSockListenCallbackObjCmd,
    NsTclSockListenObjCmd,
    NsTclSockNReadObjCmd,
    NsTclSockOpenObjCmd,
    NsTclSockSetBlockingObjCmd,
    NsTclSockSetNonBlockingObjCmd,
    NsTclSocketPairObjCmd,
    NsTclStartContentObjCmd,
    NsTclStrcollObjCmd,
    NsTclStrftimeObjCmd,
    NsTclStripHtmlObjCmd,
    NsTclParseHtmlObjCmd,
    NsTclSymlinkObjCmd,
    NsTclThreadObjCmd,
    NsTclTimeObjCmd,
    NsTclTrimObjCmd,
    NsTclTruncateObjCmd,
    NsTclUnRegisterOpObjCmd,
    NsTclUnRegisterUrl2FileObjCmd,
    NsTclUnquoteHtmlObjCmd,
    NsTclUnscheduleObjCmd,
    NsTclUrl2FileObjCmd,
    NsTclUrlDecodeObjCmd,
    NsTclUrlEncodeObjCmd,
    NsTclUrlSpaceObjCmd,
    NsTclValidUtf8ObjCmd,
    NsTclWriteContentObjCmd,
    NsTclWriteFpObjCmd,
    NsTclWriteObjCmd,
    NsTclWriterObjCmd,
    TclX_KeyldelObjCmd,
    TclX_KeylgetObjCmd,
    TclX_KeylkeysObjCmd,
    TclX_KeylsetObjCmd;

NS_EXTERN Ns_LogSeverity Ns_LogRequestDebug;
NS_EXTERN Ns_LogSeverity Ns_LogConnchanDebug;
NS_EXTERN Ns_LogSeverity Ns_LogUrlspaceDebug;
NS_EXTERN Ns_LogSeverity Ns_LogTimeoutDebug;
NS_EXTERN Ns_LogSeverity Ns_LogNsSetDebug;
NS_EXTERN Ns_LogSeverity Ns_LogMemoryDebug;
NS_EXTERN Ns_LogSeverity Ns_LogQuicDebug;
NS_EXTERN Ns_AtomicUint32 NsWriterBandwidthManagement;

NS_EXTERN const char *nsBuildDate;

/*
 * Libnsd initialization routines.
 */
NS_EXTERN void NsInitBinder(void);
NS_EXTERN void NsInitCallbacks(void);
NS_EXTERN void NsInitConf(void);
NS_EXTERN void NsInitDNS(void);
NS_EXTERN void NsInitDrivers(void);
NS_EXTERN void NsInitFd(void);
NS_EXTERN void NsInitHttptime(void);
NS_EXTERN void NsInitInfo(void);
NS_EXTERN void NsInitLimits(void);
NS_EXTERN void NsInitListen(void);

NS_EXTERN void NsInitLog(void);
NS_EXTERN void NsInitModLoad(void);
NS_EXTERN void NsInitOpenSSL(void);
NS_EXTERN void NsInitProcInfo(void);
NS_EXTERN void NsInitQueue(void);
NS_EXTERN void NsInitRandom(void);
NS_EXTERN void NsInitRequests(void);
NS_EXTERN void NsInitSched(void);
NS_EXTERN void NsInitServers(void);
NS_EXTERN void NsInitSet(void);
NS_EXTERN void NsInitSls(void);
NS_EXTERN void NsInitSockCallback(void);
NS_EXTERN void NsInitTask(void);
NS_EXTERN void NsInitTcl(void);
NS_EXTERN void NsInitTclEnv(void);
NS_EXTERN void NsInitUrl2File(void);

NS_EXTERN void NsConfigAdp(void);
NS_EXTERN void NsConfigLog(void);
NS_EXTERN void NsConfigFastpath(void);
NS_EXTERN void NsConfigMimeTypes(void);
NS_EXTERN void NsConfigDNS(void);

NS_EXTERN void NsConfigRedirects(void);
NS_EXTERN void NsConfigVhost(void);
NS_EXTERN void NsConfigEncodings(void);
NS_EXTERN void NsConfigTcl(void);
NS_EXTERN void NsConfigTclHttp(void);

/*
 * sockaddr.c: Private destination selection for timed TCP connects.
 */

NS_EXTERN void NsSockaddrSort(const struct sockaddr *const *addresses,
                              TCL_SIZE_T count, bool hasLocalAddress,
                              TCL_SIZE_T *orderPtr) NS_GNUC_NONNULL(1,4);

/*
 * dns.c: Private timed and incremental DNS resolution.
 */

typedef struct Ns_DnsRequest Ns_DnsRequest;
NS_EXTERN Ns_DnsStatus NsGetAddrByHostStatus(Tcl_DString *dsPtr, const char *host, bool all)
    NS_GNUC_NONNULL(1,2);
NS_EXTERN Ns_ReturnCode NsDnsLookupTimed(Tcl_DString *dsPtr, const char *key,
                                        bool reverse, bool all, const Ns_Time *deadlinePtr,
                                        Ns_DnsStatus *statusPtr) NS_GNUC_NONNULL(1,2,5,6);
NS_EXTERN bool NsDnsGetCached(const char *host, Tcl_DString *dsPtr,
                              Ns_Time *waitPtr, bool *cacheEnabledPtr) NS_GNUC_NONNULL(1,2,3,4);
NS_EXTERN bool NsDnsStart(const char *host, Tcl_DString *dsPtr,
                         Ns_DnsRequest **requestPtr, Ns_Time *waitPtr) NS_GNUC_NONNULL(1,2,3,4);
NS_EXTERN NS_SOCKET NsDnsResults(Ns_DnsRequest *requestPtr,
                                Tcl_DString *v6Ptr, Tcl_DString *v4Ptr,
                                bool *done6Ptr, bool *done4Ptr) NS_GNUC_NONNULL(1,2,3,4,5);
NS_EXTERN void NsDnsCancel(Ns_DnsRequest *requestPtr) NS_GNUC_NONNULL(1);

/*
 * Type based function prototypes
 */

NS_EXTERN Ns_UrlSpaceContextFilterEvalProc NsUrlSpaceContextFilterEval;
NS_EXTERN Ns_ArgProc NsAdpPageArgProc;
NS_EXTERN Ns_ArgProc NsConnArgProc;
NS_EXTERN Ns_ArgProc NsMountUrl2FileArgProc;
NS_EXTERN Ns_ArgProc NsTclSockArgProc;
NS_EXTERN Ns_ArgProc NsTclThreadArgProc;
NS_EXTERN Ns_ConnLocationProc NsTclConnLocation;
NS_EXTERN Ns_FilterProc NsShortcutFilterProc NS_GNUC_CONST;
NS_EXTERN Ns_FilterProc NsTclFilterProc;
NS_EXTERN Ns_OpProc NsAdpPageProc;
NS_EXTERN Ns_OpProc NsTclRequestProc;
NS_EXTERN Ns_SchedProc NsTclSchedProc;
NS_EXTERN Ns_ServerRootProc NsTclServerRoot;
NS_EXTERN Ns_SockProc NsTclSockProc;
NS_EXTERN Ns_TclTraceProc NsTclTraceProc;
NS_EXTERN Ns_ThreadProc NsConnThread NS_GNUC_NORETURN;
NS_EXTERN Ns_ThreadProc NsTclThread NS_GNUC_NORETURN;
NS_EXTERN Ns_Url2FileProc NsMountUrl2FileProc;
NS_EXTERN Ns_Url2FileProc NsTclUrl2FileProc;
#ifdef NS_WITH_DEPRECATED
NS_EXTERN Ns_UrlToFileProc NsUrlToFileProc NS_GNUC_DEPRECATED_FOR(Ns_FastUrl2FileProc);
#endif
NS_EXTERN Tcl_AppInitProc NsTclAppInit;


/*
 *----------------------------------------------------------------------
 * Function prototypes grouped by source files.
 *----------------------------------------------------------------------
 */

/*
 * ADP routines.
 */

NS_EXTERN int NsAdpAppend(NsInterp *itPtr, const char *buf, TCL_SIZE_T len)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN int NsAdpFlush(NsInterp *itPtr, bool doStream)
    NS_GNUC_NONNULL(1);

NS_EXTERN int NsAdpDebug(NsInterp *itPtr, const char *debugHost, const char *debugPort, const char *debugProcs)
    NS_GNUC_NONNULL(1);

NS_EXTERN int NsAdpEval(NsInterp *itPtr, TCL_SIZE_T objc, Tcl_Obj *const* objv, const char *resvar)
    NS_GNUC_NONNULL(1);

NS_EXTERN int NsAdpSource(NsInterp *itPtr, TCL_SIZE_T objc, Tcl_Obj *const* objv, const char *resvar)
    NS_GNUC_NONNULL(1);

NS_EXTERN int NsAdpInclude(NsInterp *itPtr, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                           const char *file, const Ns_Time *expiresPtr)
    NS_GNUC_NONNULL(1,4);

NS_EXTERN void NsAdpParse(NsInterp *itPtr, AdpCode *codePtr, char *adp, unsigned int flags,
                          const char* file)
    NS_GNUC_NONNULL(1,2,3);

NS_EXTERN void NsAdpFreeCode(AdpCode *codePtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN void NsAdpLogError(NsInterp *itPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN void NsAdpInit(NsInterp *itPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN void NsAdpReset(NsInterp *itPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN void NsAdpFree(NsInterp *itPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN char *NsParseTagEnd(char *str) NS_GNUC_CONST
    NS_GNUC_NONNULL(1);

NS_EXTERN Ns_ReturnCode
NsAdpTagSetLookup(ClientData clientData, const char *name, AdpTagSet **tagsetPtrPtr, bool *isDefault)
    NS_GNUC_NONNULL(1,2,3,4);


/*
 * auth.c
 */
NS_EXTERN void NsParseAuth(Conn *connPtr, const char *auth)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN Ns_ReturnCode NsAuthorizeRequest(NsServer *servPtr,
                                           const char *method, const char *url,
                                           const char *user, const char *passwd, const char *peer)
    NS_GNUC_NONNULL(1,2,3);
NS_EXTERN void NsGetAuthprocs(Tcl_DString *dsPtr, NsServer *servPtr)
    NS_GNUC_NONNULL(1,2);

/*
 * binder.c
 */
NS_EXTERN Ns_ReturnCode NsPreBind(const char *args, const char *file, NS_SOCKET inetdSock);
NS_EXTERN void NsClosePreBound(void);

/*
 * callbacks.c
 */
NS_EXTERN void NsGetCallbacks(Tcl_DString *dsPtr) NS_GNUC_NONNULL(1);

NS_EXTERN void NsStartShutdownProcs(void);
NS_EXTERN void NsWaitShutdownProcs(const Ns_Time *toPtr);

NS_EXTERN void NsRunPreStartupProcs(void);
NS_EXTERN void NsRunSignalProcs(void);
NS_EXTERN void NsRunStartupProcs(void);
NS_EXTERN void NsRunAtReadyProcs(void);
NS_EXTERN void NsRunAtExitProcs(void);

/*
 * cls.c
 */
NS_EXTERN void NsClsCleanup(Conn *connPtr) NS_GNUC_NONNULL(1);

/*
 * compress.c
 */
NS_EXTERN void NsCompressStreamDone(Ns_CompressStream *cStream, bool keepState)
    NS_GNUC_NONNULL(1);

/*
 * config.c
 */
NS_EXTERN void NsConfigEval(const char *config, const char *configFileName,
                            int argc, char *const *argv, int optionIndex)  NS_GNUC_NONNULL(1,2,4);

NS_EXTERN void NsConfigMarkAsRead(const char *section, size_t i) NS_GNUC_NONNULL(1);
NS_EXTERN const char *NsConfigRead(const char *file) NS_GNUC_MALLOC NS_GNUC_NONNULL(1);
NS_EXTERN Ns_Set *NsConfigSectionGetFiltered(const char *section, char filter) NS_GNUC_NONNULL(1);

NS_EXTERN Ns_ReturnCode NsConfigFragmentsCollect(const char *path,
                                                 Ns_DList *namesPtr,
                                                 Ns_DList *contentsPtr,
                                                 bool *isDirectoryPtr)
    NS_GNUC_NONNULL(1,2,3);
NS_EXTERN Ns_ReturnCode NsConfigFragmentsEval(const Ns_DList *namesPtr,
                                              const Ns_DList *contentsPtr,
                                              bool cfgIsDir,
                                              int argc, char *const* argv,
                                              int firstArgIndex)
    NS_GNUC_NONNULL(1,2,5);
NS_EXTERN void NsConfigFragmentsFree(Ns_DList *namesPtr, Ns_DList *contentsPtr)
    NS_GNUC_NONNULL(1,2);

/*
 * conn.c
 */
NS_EXTERN const char * NsConnIdStr(const Ns_Conn *conn)
    NS_GNUC_NONNULL(1) NS_GNUC_CONST;

NS_EXTERN void NsConnTimeStatsFinalize(const Ns_Conn *conn)
    NS_GNUC_NONNULL(1);

NS_EXTERN void NsConnTimeStatsUpdate(Ns_Conn *conn)
    NS_GNUC_NONNULL(1);

NS_EXTERN Ns_ReturnCode NsConnReturnRedirect(Ns_Conn *conn, const char *url, bool warnEncoding)
    NS_GNUC_NONNULL(1);

NS_EXTERN Ns_ReturnCode NsConnRequire(Tcl_Interp *interp, unsigned int flags, Ns_Conn **connPtr, int *tclResultPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN char *NsDStringAppendConnFlags(Tcl_DString *dsPtr, unsigned int flags)
    NS_GNUC_NONNULL(1);

NS_EXTERN void NsParseContentTypeParams(const char *typeStart, const char *typeEnd,
                                        const char *p, const char *end,
                                        NsContentTypeParams *paramsPtr) NS_GNUC_NONNULL(1,2,3,4,5);
/*
 * connchan.c
 */
NS_EXTERN NsConnChan *NsConnChanGet(Tcl_Interp *interp, NsServer *servPtr, const char *name)
    NS_GNUC_NONNULL(2,3);

NS_EXTERN unsigned long NsConnChanGetSendErrno(Tcl_Interp *interp, NsServer *servPtr, const char *name)
    NS_GNUC_NONNULL(2,3);

NS_EXTERN int NsConnChanWrite(Tcl_Interp *interp, const char *connChanName, const char *msgString,
                              TCL_SIZE_T msgLength, ssize_t *bytesSentPtr, unsigned long *errnoPtr)
    NS_GNUC_NONNULL(1,2,3,5,6);


/*
 * dlist.c
 */
NS_EXTERN bool Ns_DListAddUnique(Ns_DList *dlPtr, void *element) NS_GNUC_NONNULL(1);
NS_EXTERN bool Ns_DListDelete(Ns_DList *dlPtr, void *element) NS_GNUC_NONNULL(1);
NS_EXTERN char * Ns_DListSaveString(Ns_DList *dlPtr, const char *string) NS_GNUC_NONNULL(1);
NS_EXTERN size_t Ns_DListCapacity(const Ns_DList *dlPtr)  NS_GNUC_PURE NS_GNUC_NONNULL(1);
NS_EXTERN void Ns_DListAppend(Ns_DList *dlPtr, void *element) NS_GNUC_NONNULL(1);
NS_EXTERN void Ns_DListFree(Ns_DList *dlPtr) NS_GNUC_NONNULL(1);
NS_EXTERN void Ns_DListFreeElements(Ns_DList *dlPtr) NS_GNUC_NONNULL(1);
NS_EXTERN void Ns_DListFreeRange(Ns_DList *dlPtr, size_t from, size_t to_excl, bool clear) NS_GNUC_NONNULL(1);
NS_EXTERN void Ns_DListInit(Ns_DList *dlPtr) NS_GNUC_NONNULL(1);
NS_EXTERN void Ns_DListReset(Ns_DList *dlPtr) NS_GNUC_NONNULL(1);
NS_EXTERN void Ns_DListSetCapacity(Ns_DList *dlPtr, size_t new_cap)  NS_GNUC_NONNULL(1);
NS_EXTERN void Ns_DListSetFreeProc(Ns_DList *dlPtr, Ns_FreeProc freeProc)  NS_GNUC_NONNULL(1);
NS_EXTERN void Ns_DListSetLength(Ns_DList *dlPtr, size_t new_size) NS_GNUC_NONNULL(1);
NS_EXTERN size_t Ns_SetSplitDList(const Ns_Set *set, char sep, Ns_DList *out)
    NS_GNUC_NONNULL(1,3);

/*
 * dns.c
 */
NS_EXTERN bool NsHostnameIsNumericIP(const char *hostname) NS_GNUC_PURE
    NS_GNUC_NONNULL(1);

/*
 * driver.c
 */
NS_EXTERN void NsAddNslogEntry(Sock *sockPtr, int statusCode, Ns_Conn *connPtr, const char *headers)
    NS_GNUC_NONNULL(1);

NS_EXTERN Ns_ReturnCode NsDispatchRequest(Sock *sockPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN TCL_SIZE_T NsDriverBindAddresses(Driver *drvPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN Ns_Driver *NsDriverFromConfigSection(const char *section)
    NS_GNUC_NONNULL(1);

NS_EXTERN NS_TLS_SSL_CTX *NsDriverLookupHostCtx(Tcl_DString *hostDs, const char *hostName, Ns_Driver *drvPtr)
    NS_GNUC_NONNULL(1,3);

NS_EXTERN size_t NsDriversOfType(Ns_DList *dlPtr, const char *type)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN void NsDriverMapVirtualServers(void);

NS_EXTERN void NsDriverAppendRequestLimitDiagnostic(Tcl_DString *dsPtr, const Sock *sockPtr,
                                                     unsigned int flags)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN ssize_t NsDriverRecv(Sock *sockPtr, struct iovec *bufs, int nbufs, Ns_Time *timeoutPtr)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN ssize_t NsDriverSend(Sock *sockPtr, const struct iovec *bufs, int nbufs, unsigned int flags)
    NS_GNUC_NONNULL(1);

NS_EXTERN Ns_ReturnCode NsDriverSendWait(Sock *sockPtr, const Ns_Time *timeoutPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN bool NsSockPeerAborted(const Sock *sockPtr)
    NS_GNUC_NONNULL(1) NS_GNUC_PURE;

NS_EXTERN bool NsConnPeerAborted(const Conn *connPtr)
    NS_GNUC_NONNULL(1) NS_GNUC_PURE;

NS_EXTERN ssize_t NsDriverSendFile(Sock *sockPtr, Ns_FileVec *bufs, int nbufs, unsigned int flags)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN bool NsDriverEncodeResponseHeaders(Sock *sockPtr,  double httpVersion, int statusCode,
                                             const Ns_Set *headers,
                                             void *out_obj, size_t *out_len)
    NS_GNUC_NONNULL(1,4,5);


NS_EXTERN int NSDriverClientOpen(Tcl_Interp *interp, const char *driverName,
                                 const char *url, const char *httpMethod, const char *version,
                                 const char *udsPath,
                                 const Ns_Time *timeoutPtr, Tcl_DString *dsPtr,
                                 Ns_URL *parsedUrlPtr, Sock **sockPtrPtr)
    NS_GNUC_NONNULL(1,3,4,5,7,8,9,10);

NS_EXTERN int NSDriverSockNew(Tcl_Interp *interp, NS_SOCKET sock,
                              const char *protocol, const char *driverName, const char *methodName,
                              Sock **sockPtrPtr)
    NS_GNUC_NONNULL(1,3,5,6);

NS_EXTERN Request *NsGetRequest(Sock *sockPtr, const Ns_Time *nowPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN int NsSockAccept(Ns_Driver *drvPtr, NS_SOCKET sock, Ns_Sock **sockPtrPtr, const Ns_Time *nowPtr, void *arg)
    NS_GNUC_NONNULL(1,3,4);

NS_EXTERN void NsSockRelease(Ns_Sock *sockPtr, bool keep)
    NS_GNUC_NONNULL(1);

NS_EXTERN Request *NsSockEnsureRequest(Sock *sockPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN void NsSockClose(Sock *sockPtr, int keep)
    NS_GNUC_NONNULL(1);

NS_EXTERN unsigned int NsSockDeliveryRefs(const Ns_Sock *sock)
    NS_GNUC_NONNULL(1);

#ifdef NS_DRIVER_MEM_STATS

NS_EXTERN void NsWriterMemStatsLog(uint64_t iter);
#endif

NS_EXTERN void NsDriverStartSpoolers(Driver *drvPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN void NsStopDrivers(const Ns_Time *deadlinePtr) NS_GNUC_NONNULL(1);
NS_EXTERN void NsStopSpoolers(void);

NS_EXTERN void NsWakeupDriver(const Driver *drvPtr) NS_GNUC_NONNULL(1);

NS_EXTERN void NsWriterLock(void);
NS_EXTERN void NsWriterUnlock(void);
NS_EXTERN void NsWriterFinish(NsWriterSock *wrSockPtr)
    NS_GNUC_NONNULL(1);

/*
 * encoding.c
 */

NS_EXTERN const char *NsFindCharset(const char *mimetype, size_t *lenPtr)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN bool NsEncodingIsUtf8(const Tcl_Encoding encoding)
    NS_GNUC_PURE;

NS_EXTERN Ns_ReturnCode NsGetFallbackEncoding(Tcl_Interp *interp, NsServer *servPtr,
                                              Tcl_Obj *fallbackCharsetObj, bool fromConfig,
                                              Tcl_Encoding *encodingPtr)
    NS_GNUC_NONNULL(1,5);

/*
 * filter.c
 */
NS_EXTERN void NsGetTraces(Tcl_DString *dsPtr, const NsServer *servPtr) NS_GNUC_NONNULL(1,2);
NS_EXTERN void NsGetFilters(Tcl_DString *dsPtr, const NsServer *servPtr) NS_GNUC_NONNULL(1,2);

typedef struct NsFilterTiming {
    size_t index;
    int64_t durationUs;
} NsFilterTiming;

NS_EXTERN bool NsGetMonotonicTime(Ns_Time *timePtr) NS_GNUC_NONNULL(1);
NS_EXTERN Ns_ReturnCode NsRunFilters(Ns_Conn *conn, Ns_FilterType why,
                                    NsFilterTiming *timingPtr) NS_GNUC_NONNULL(1);
NS_EXTERN void NsRunCleanups(Ns_Conn *conn) NS_GNUC_NONNULL(1);
NS_EXTERN void NsRunTraces(Ns_Conn *conn) NS_GNUC_NONNULL(1);
NS_EXTERN void NsRunSelectedTraces(Ns_Conn *conn, const char *traceProcDescription)
    NS_GNUC_NONNULL(1,2);

/*
 * info.c
 */
NS_EXTERN bool NsTcmallocGetNumericProperty(const char *name, size_t *valuePtr) NS_GNUC_NONNULL(1,2);
NS_EXTERN bool NsTcmallocNumericPropertiesAvailable(void);
NS_EXTERN void NsLogMemoryStatsDelta(const char *context, const ConnPool *poolPtr,
                                     uintptr_t threadId, const char *detail,
                                     size_t beforeAllocated, size_t minAbsDelta)
    NS_GNUC_NONNULL(1);

/*
 * limits.c
 */
NS_EXTERN NsLimits *NsGetRequestLimits(NsServer *servPtr, const char *method, const char *url)
    NS_GNUC_NONNULL(1,2,3);

/*
 * listen.c
 */
NS_EXTERN NS_SOCKET NsSockListenCallback(const char *addr, unsigned short port,
                                         Ns_SockProc *proc, bool doBind, void *arg,
                                         Ns_Callback *freeProc)
    NS_GNUC_NONNULL(3,5);
NS_EXTERN void NsSockCloseListenCallback(NS_SOCKET sock);


/*
 * log.c
 */
NS_EXTERN void NsLogOpen(void);

/*
 * mimetypes.c
 */
NS_EXTERN void NsGetMimeTypes(Tcl_DString *dsPtr) NS_GNUC_NONNULL(1);

/*
 * modload.c
 */
#ifdef NS_WITH_DEPRECATED
NS_EXTERN void NsInitStaticModules(const char *server);
#endif
NS_EXTERN Tcl_Obj *NsGetLoadedModulesObj(const NsServer *servPtr) NS_GNUC_NONNULL(1);

/*
 * nsconf.c
 */
NS_EXTERN void NsConfUpdate(void);

NS_EXTERN void NsStartDrivers(void);
NS_EXTERN void NsWaitDriversShutdown(const Ns_Time *toPtr);

/*
 * nswin32.c
 */
#ifdef _WIN32
NS_EXTERN Ns_ReturnCode NsConnectService(void);
NS_EXTERN Ns_ReturnCode NsInstallService(char *service) NS_GNUC_NONNULL(1);
NS_EXTERN Ns_ReturnCode NsRemoveService(char *service) NS_GNUC_NONNULL(1);
#endif

/*
 * op.c
 */
NS_EXTERN void NsGetRequest2(NsServer *servPtr, const char *method, const char *url,
                             unsigned int flags, Ns_UrlSpaceOp op,
                             Ns_UrlSpaceContextFilterEvalProc proc, void *context,
                             Ns_OpProc **procPtr, Ns_Callback **deletePtr, void **argPtr,
                             unsigned int *flagsPtr)
    NS_GNUC_NONNULL(1,2,2,8,9,10,11);

NS_EXTERN void NsGetRequestProcs(Tcl_DString *dsPtr, const char *server)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN Ns_ReturnCode NsConnRunProxyRequest(Ns_Conn *conn)
    NS_GNUC_NONNULL(1);


/*
 * pathname.c
 */
NS_EXTERN const char *NsPageRoot(Tcl_DString *dsPtr, const NsServer *servPtr, const char *host)
    NS_GNUC_NONNULL(1,2);

/*
 * pidfile.c
 */
NS_EXTERN void NsCreatePidFile(void);
NS_EXTERN void NsRemovePidFile(void);

/*
 * proc.c
 */
NS_EXTERN ns_funcptr_t NsGetProcFunction(const char *description) NS_GNUC_NONNULL(1);

/*
 * progress.c
 */

NS_EXTERN void NsConfigProgress(void);
NS_EXTERN void NsUpdateProgress(Ns_Sock *sock) NS_GNUC_NONNULL(1);

/*
 * queue.c
 */

NS_EXTERN Ns_Set *NsHeaderSetGet(size_t size);

NS_EXTERN Ns_ReturnCode NsQueueConn(Sock *sockPtr, const Ns_Time *nowPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN void NsEnsureRunningConnectionThreads(const NsServer *servPtr, ConnPool *poolPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN void NsMapPool(ConnPool *poolPtr, const char *mapString, unsigned int flags)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN const char *NsPoolName(const char *poolName)
        NS_GNUC_NONNULL(1) NS_GNUC_PURE;

NS_EXTERN size_t NsPoolAllocateThreadSlot(ConnPool *poolPtr, uintptr_t threadID)
    NS_GNUC_NONNULL(1);

NS_EXTERN int NsPoolTotalRate(ConnPool *poolPtr, size_t slot, int rate, int *writerThreadCount)
    NS_GNUC_NONNULL(1,4);

NS_EXTERN void NsPoolAddBytesSent(ConnPool *poolPtr, Tcl_WideInt bytesSent)
    NS_GNUC_NONNULL(1);

NS_EXTERN void NsLogMemoryStats(const char *context, const ConnPool *poolPtr,
                                uintptr_t threadId, const char *detail)
    NS_GNUC_NONNULL(1);


/*
 * range.c
 */
NS_EXTERN int NsConnParseRange(Ns_Conn *conn, const char *type,
                               int fd, const void *data, size_t objLength,
                               Ns_FileVec *bufs, int *nbufsPtr, Tcl_DString *dsPtr)
    NS_GNUC_NONNULL(1,2,7,8);

/*
 * request.c
 */
NS_EXTERN Ns_ReturnCode NsParseRequest(Ns_Request *request, const char *line, size_t len,
                                      const char **reasonPtr);
NS_EXTERN void NsParseAcceptEncoding(double version, const char *hdr, bool *gzipAcceptPtr, bool *brotliAcceptPtr)
    NS_GNUC_NONNULL(2,3,4);

/*
 * return.c
 */
NS_EXTERN const char *NsHttpStatusPhrase(int statusCode)
    NS_GNUC_PURE NS_GNUC_RETURNS_NONNULL;

/*
 * sched.c
 */
NS_EXTERN void NsGetSchedulerStats(Tcl_Interp *interp) NS_GNUC_NONNULL(1);
NS_EXTERN void NsGetScheduled(Tcl_DString *dsPtr) NS_GNUC_NONNULL(1);
NS_EXTERN void NsStartSchedShutdown(void);
NS_EXTERN void NsWaitSchedShutdown(const Ns_Time *toPtr);

/*
 * server.c
 */
NS_EXTERN void NsInitServer(const char *server, Ns_ServerInitProc *initProc)
    NS_GNUC_NONNULL(1);
NS_EXTERN void NsRegisterServerInit(Ns_ServerInitProc *proc)
    NS_GNUC_NONNULL(1);

NS_EXTERN NsServer *NsGetInitServer(void) NS_GNUC_PURE;
NS_EXTERN NsServer *NsGetServer(const char *server) NS_GNUC_NONNULL(1);
NS_EXTERN NsServer *NsGetServerRequired(const char *server) NS_GNUC_NONNULL(1) NS_GNUC_RETURNS_NONNULL;
NS_EXTERN NsServer *NsGetServerDebug(const char *server, const char *caller);
NS_EXTERN void NsStartServers(void);
NS_EXTERN void NsStopServers(const Ns_Time *toPtr) NS_GNUC_NONNULL(1);
NS_EXTERN void NsStartServer(const NsServer *servPtr) NS_GNUC_NONNULL(1);
NS_EXTERN void NsStopServer(NsServer *servPtr) NS_GNUC_NONNULL(1);
NS_EXTERN void NsWaitServer(NsServer *servPtr, const Ns_Time *toPtr) NS_GNUC_NONNULL(1,2);
NS_EXTERN bool NsServerRootProcEnabled(const NsServer *servPtr);

/*
 * set.c
 */
#ifdef NS_SET_DSTRING
NS_EXTERN void NsSetDataPrealloc(Ns_Set *set, TCL_SIZE_T size)
    NS_GNUC_NONNULL(1);
#endif

NS_EXTERN size_t NsSetGetCmpAppend(const Ns_Set *set, const char *key, bool all, int (*cmp)(const char *, const char *), Tcl_DString *dsPtr)
    NS_GNUC_NONNULL(1,2,4,5);

NS_EXTERN size_t NsSetGetCmpDListAppend(const Ns_Set *set, const char *key, bool all, int (*cmp)(const char *, const char *), Ns_DList *dlPtr, bool getIdx)
    NS_GNUC_NONNULL(1,2,4,5);

NS_EXTERN void NsSetResize(Ns_Set *set, size_t newSize, int bufferSize)
    NS_GNUC_NONNULL(1);

/*
 * sls.c
 */
NS_EXTERN void NsSlsCleanup(Sock *sockPtr) NS_GNUC_NONNULL(1);

/*
 * sock.c
 */
NS_EXTERN const char *NsPosixErrorCodeName(int errorCode) NS_GNUC_PURE NS_GNUC_RETURNS_NONNULL;
NS_EXTERN const char *NsSockSetRecvErrorCode(const Sock *sockPtr, Tcl_Interp *interp)
    NS_GNUC_NONNULL(1,2);
NS_EXTERN bool NsSockRetryCode(int errorCode) NS_GNUC_CONST;

NS_EXTERN int NsPoll(struct pollfd *pfds, NS_POLL_NFDS_TYPE nfds, const Ns_Time *timeoutPtr);

/*
 * sockcallback.c
 */
NS_EXTERN void NsGetSockCallbacks(Tcl_DString *dsPtr) NS_GNUC_NONNULL(1);
NS_EXTERN void NsStartSockShutdown(void);
NS_EXTERN void NsWaitSockShutdown(const Ns_Time *toPtr);
NS_EXTERN bool NsSockCallbackIsCurrentThread(void);

/*
 * str.c
 */
NS_EXTERN void NsHexPrint(const char *msg, const unsigned char *octets, size_t octetLength,
                          unsigned int perLine, bool withChar)
    NS_GNUC_NONNULL(1,2);
NS_EXTERN Tcl_Obj *NsStringObj(const char* chars);

/*
 * task.c
 */
NS_EXTERN void NsStartTaskQueueShutdown(void);
NS_EXTERN void NsWaitTaskQueueShutdown(const Ns_Time *toPtr);

/*
 * tclcmds.c
 */
NS_EXTERN void NsTclAddBasicCmds(NsInterp *itPtr) NS_GNUC_NONNULL(1);
NS_EXTERN void NsTclAddServerCmds(NsInterp *itPtr) NS_GNUC_NONNULL(1);


/*
 * tclfile.c
 */
NS_EXTERN void NsTclFreeChannels(NsInterp *itPtr) NS_GNUC_NONNULL(1);

/*
 * tclinit.c
 */
NS_EXTERN NsInterp *NsGetInterpData(Tcl_Interp *interp)  NS_GNUC_NONNULL(1);
NS_EXTERN void NsFreeConnInterp(Conn *connPtr)           NS_GNUC_NONNULL(1);
NS_EXTERN void NsIdleCallback(NsServer *servPtr)         NS_GNUC_NONNULL(1);
NS_EXTERN void NsTclInitServer(const char *server)       NS_GNUC_NONNULL(1);
NS_EXTERN Tcl_Interp *NsTclCreateInterp(void)            NS_GNUC_RETURNS_NONNULL;
NS_EXTERN Tcl_Interp *NsTclAllocateInterp(const NsServer *servPtr) NS_GNUC_RETURNS_NONNULL;
NS_EXTERN void NsTclRunAtClose(NsInterp *itPtr)          NS_GNUC_NONNULL(1);

/*
 * tclcrypto.c
 */
#ifdef HAVE_OPENSSL_EVP_H
NS_EXTERN BIO *NsPemOpenReadStream(const char *fnOrData)  NS_GNUC_NONNULL(1);
#endif

/*
 * tcljob.c
 */
NS_EXTERN void NsStartJobsShutdown(void);
NS_EXTERN void NsWaitJobsShutdown(const Ns_Time *toPtr);

/*
 * tclhttp.c
 */
NS_EXTERN void NsInitHttp(NsServer *servPtr)
    NS_GNUC_NONNULL(1);
NS_EXTERN void NsStopHttp(NsServer *servPtr)
    NS_GNUC_NONNULL(1);

/*
 * tcljson.c
 */
NS_EXTERN void NsAtomJsonInit(void);
NS_EXTERN bool NsJsonNumberIsValid(const unsigned char *bytes, size_t length, bool *integerPtr)
    NS_GNUC_NONNULL(1);
/*
 * tcljob.c
 */
NS_EXTERN void NsTclInitQueueType(void);

/*
 * tclmisc.c
 */
NS_EXTERN size_t NsTclHash(const char *inputString) NS_GNUC_PURE
    NS_GNUC_NONNULL(1);

NS_EXTERN Tcl_Obj *NsEncodedObj(unsigned char *octets, size_t octetLength,
                              char *outputBuffer, Ns_BinaryEncoding encoding)
    NS_GNUC_RETURNS_NONNULL NS_GNUC_NONNULL(1);

NS_EXTERN TCL_SIZE_T NsEncodedObjScratchSize(Ns_BinaryEncoding encoding, size_t octetLength)
    NS_GNUC_PURE;

/*
 * tclobj.c
 */
NS_EXTERN void NsTclInitAddrType(void);
NS_EXTERN bool NsTclObjIsByteArray(const Tcl_Obj *objPtr) NS_GNUC_NONNULL(1);
NS_EXTERN bool NsTclObjIsEncodedByteArray(const Tcl_Obj *objPtr) NS_GNUC_NONNULL(1);
NS_EXTERN Tcl_Obj *NsTclListSort(Tcl_Interp *interp, Tcl_Obj *listObj) NS_GNUC_NONNULL(2);
NS_EXTERN Tcl_Obj *NsTclDictSort(Tcl_Interp *interp, Tcl_Obj *listObj) NS_GNUC_NONNULL(2);

/*
 * tclobjv.c
 */
NS_EXTERN void NsTclInitSpecType(void);
NS_EXTERN void NsTclInitMemUnitType(void);

/*
 * tclrequest.c
 */
NS_EXTERN Ns_AuthorizeRequestProc NsTclAuthorizeRequestProc;
NS_EXTERN Ns_AuthorizeUserProc    NsTclAuthorizeUserProc;
NS_EXTERN bool NsTclTimeoutException(Tcl_Interp *interp)
    NS_GNUC_NONNULL(1);

/*
 * tcltime.c
 */
NS_EXTERN void NsTclInitTimeType(void);

/*
 * tclvar.c
 */
NS_EXTERN struct Bucket *NsTclCreateBuckets(const NsServer *servPtr, int nbuckets)
    NS_GNUC_NONNULL(1);


#ifdef NS_WITH_DEPRECATED
/*
 * tclxkeylist.c
 */
NS_EXTERN void NsTclInitKeylistType(void);
#endif

/*
 * tls.c
 */
NS_EXTERN int NsTLSGetParameters(NsInterp *itPtr, bool tlsContext, int insecureInt,
                                 const char *cert, const char* key,
                                 const char *caFile, const char *caPath,
                                 const char **caFilePtr, const char **caPathPtr)
    NS_GNUC_NONNULL(1,8,9);

NS_EXTERN void NsTLSAddOutputHeaders(Ns_Set *outputHeaders, const Ns_Sock *sockPtr)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN Ns_ReturnCode NsTLSAddClientCertInfo(Tcl_Interp *interp, NS_TLS_SSL *ssl, Tcl_Obj *dictObj)
        NS_GNUC_NONNULL(2,3);

NS_EXTERN Ns_ReturnCode NsTLSAddClientCertDetails(Tcl_Interp *interp, NS_TLS_SSL *ssl, Tcl_Obj *dictObj)
        NS_GNUC_NONNULL(2,3);

NS_EXTERN void NsTLSDrainErrorStack(Ns_LogSeverity severity, const char *errorContext, unsigned long sslERRcode)
    NS_GNUC_NONNULL(2);


/*
 * unix.c
 */
NS_EXTERN void NsBlockSignals(bool debug);
NS_EXTERN void NsBlockSignal(int signal);

NS_EXTERN int  NsHandleSignals(void);

NS_EXTERN Ns_ReturnCode NsMemMap(const char *path, size_t size, int mode, FileMap *mapPtr)
    NS_GNUC_NONNULL(1,4);

NS_EXTERN void NsMemUmap(const FileMap *mapPtr)
    NS_GNUC_NONNULL(1);

NS_EXTERN void NsRestoreSignals(void);
NS_EXTERN void NsSendSignal(int sig);
NS_EXTERN void NsUnblockSignal(int signal);

/*
 * url.c
 */
NS_EXTERN char *NsUrlPathDecodeQuiet(Tcl_DString *dsPtr, const char *urlSegment,
                                     Tcl_Encoding encoding)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN bool NsUrlEncodingCheck(const char *msg, const char *inputStr, TCL_SIZE_T inputLength,
                                  Tcl_DString *repairPtr, bool *controlsPtr, const char *repairHint)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN Tcl_Obj *NsUrlToDictObj(Tcl_Interp *interp, Ns_URL *urlPtr)  NS_GNUC_NONNULL(2);

/*
 * url2file.c
 */
NS_EXTERN void NsGetUrl2FileProcs(Tcl_DString *dsPtr, const char *server)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN Ns_ReturnCode NsUrlToFile(Tcl_DString *dsPtr, NsServer *servPtr, const char *url)
    NS_GNUC_NONNULL(1,2,3);


/*
 * urlspace.c
 */
NS_EXTERN NsUrlSpaceContextSpec *NsUrlSpaceContextSpecNew(const char *field, const char *patternString)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN const char *NsUrlSpaceContextSpecAppend(Tcl_DString *dsPtr, const NsUrlSpaceContextSpec *spec)
    NS_GNUC_NONNULL(1,2);

NS_EXTERN NsUrlSpaceContextSpec *NsObjToUrlSpaceContextSpec(Tcl_Interp *interp, Tcl_Obj *ctxFilterObj)
    NS_GNUC_NONNULL(2);

NS_EXTERN void NsUrlSpaceContextInit(NsUrlSpaceContext *ctxPtr, Sock *sockPtr, const Ns_Set *headers)
    NS_GNUC_NONNULL(1);

NS_EXTERN int NsUrlSpaceContextFromSet(Tcl_Interp *interp, NsUrlSpaceContext *ctxPtr,
                                       struct sockaddr *ipPtr, Ns_Set *set)
    NS_GNUC_NONNULL(2,3,4);

/*
 * watchdog.c
 */
NS_EXTERN int NsForkWatchedProcess(void);

#endif /* NSD_H */

/*
 * Local Variables:
 * mode: c
 * c-basic-offset: 4
 * fill-column: 78
 * indent-tabs-mode: nil
 * End:
 */
