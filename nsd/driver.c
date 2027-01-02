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

/*
 * driver.c --
 *
 *      Connection I/O for loadable socket drivers.
 */


#define Ns_LogAccessDebug_DEFINED_ALREADY
#include "nsd.h"
#include "asyncwriter.h"

NS_EXPORT Ns_LogSeverity Ns_LogAccessDebug;

#ifdef HAVE_OPENSSL_EVP_H
# include "nsopenssl.h"
#endif

#ifdef NS_DRIVER_MEM_STATS
# define WRITER_MEM_STATS 1
#endif

/*
 * Constants for SockState return and reason codes.
 */
typedef enum {
    SOCK_READY =               0,
    SOCK_MORE =                1,
    SOCK_SPOOL =               2,
    SOCK_ERROR =              -1,
    SOCK_CLOSE =              -2,
    SOCK_CLOSETIMEOUT =       -3,
    SOCK_READTIMEOUT =        -4,
    SOCK_WRITETIMEOUT =       -5,
    SOCK_READERROR =          -6,
    SOCK_WRITEERROR =         -7,
    SOCK_SHUTERROR =          -8,
    SOCK_BADREQUEST =         -9,
    SOCK_ENTITYTOOLARGE =     -10,
    SOCK_BADHEADER =          -11,
    SOCK_TOOMANYHEADERS =     -12,
    SOCK_QUEUEFULL =          -13
} SockState;

typedef enum {
    DRIVER_ACCEPT_OUTCOME_ACCEPTED,
    DRIVER_ACCEPT_OUTCOME_RETRY,
    DRIVER_ACCEPT_OUTCOME_DRAINED,
    DRIVER_ACCEPT_OUTCOME_STOP
} DriverAcceptOutcome;

/*
 * Subset for spooler states
 */
typedef enum {
    SPOOLER_CLOSE =             SOCK_CLOSE,
    SPOOLER_OK =                SOCK_READY,
    SPOOLER_READERROR =         SOCK_READERROR,
    SPOOLER_WRITEERROR =        SOCK_WRITEERROR,
    SPOOLER_CLOSETIMEOUT =      SOCK_CLOSETIMEOUT
} SpoolerState;

typedef struct {
    SpoolerState spoolerState;
    SockState    sockState;
} SpoolerStateMap;


#define SINGLETON_HEADER(name, extract) \
    { name, extract, "request header field \"" name "\" is provided more than once" }

const struct {
    const char     *name;
    NsExtractedHeaderIndex  extract;
    const char     *duplicateError;
} singletonRequestHeaderFields[] = {
    SINGLETON_HEADER("authorization", NS_EXTRACTED_HEADER_AUTHORIZATION),
    SINGLETON_HEADER("content-length", NS_EXTRACTED_HEADER_CONTENT_LENGTH),
    SINGLETON_HEADER("content-type", NS_EXTRACTED_NONE),
    SINGLETON_HEADER("expect", NS_EXTRACTED_HEADER_EXPECT),
    SINGLETON_HEADER("host", NS_EXTRACTED_HEADER_HOST),
    SINGLETON_HEADER("if-match", NS_EXTRACTED_NONE),
    SINGLETON_HEADER("if-modified-since", NS_EXTRACTED_NONE),
    SINGLETON_HEADER("if-none-match", NS_EXTRACTED_NONE),
    SINGLETON_HEADER("if-range", NS_EXTRACTED_NONE),
    SINGLETON_HEADER("if-unmodified-since", NS_EXTRACTED_NONE),
    SINGLETON_HEADER("origin", NS_EXTRACTED_NONE),
    SINGLETON_HEADER("transfer-encoding", NS_EXTRACTED_NONE),
    SINGLETON_HEADER("upgrade", NS_EXTRACTED_NONE),
    SINGLETON_HEADER("user-agent", NS_EXTRACTED_NONE)
};

#undef SINGLETON_HEADER

/*
 * ServerMap maintains Host header to server mappings.
 */
static Ns_Mutex contextLock;

typedef struct ServerMap {
    NsServer        *servPtr;
    NS_TLS_SSL_CTX  *ctx;
    TCL_SIZE_T       locationLength;
    char             location[1];
} ServerMap;

/*
 * The following maintains the spooler state mapping
 */
static const SpoolerStateMap spoolerStateMap[] = {
    {SPOOLER_CLOSE,        SOCK_CLOSE},
    {SPOOLER_READERROR,    SOCK_READERROR},
    {SPOOLER_WRITEERROR,   SOCK_WRITEERROR},
    {SPOOLER_CLOSETIMEOUT, SOCK_CLOSETIMEOUT},
    {SPOOLER_OK,           SOCK_READY}
};
/*
 * The following structure manages polling.  The PollIn macro is
 * used for the common case of checking for readability.
 */

typedef struct PollData {
    unsigned int   nfds;       /* Number of fds being monitored. */
    unsigned int   maxfds;     /* Max fds (will grow as needed). */
    struct pollfd *pfds;        /* Dynamic array of poll structs. */
    Ns_Time        timeout;     /* Min timeout, if any, for next spin. */
} PollData;

/* Capacity may be released without triggering the thread holding the socket. */
#define QUEUE_RETRY_MS 50

#define PollIn(ppd, i)           (((ppd)->pfds[(i)].revents & POLLIN)  == POLLIN )
#define PollOut(ppd, i)          (((ppd)->pfds[(i)].revents & POLLOUT) == POLLOUT)
#define PollHup(ppd, i)          (((ppd)->pfds[(i)].revents & POLLHUP) == POLLHUP)



/*
 * Use this macro for non-atomic gauges only. Shared spooler and writer
 * gauges use AtomicQueueStatsDecr() to avoid racing on the zero check.
 */
#define QueueStatsDecr(counter, msg)                                      \
    do {                                                                  \
        if (likely((counter) > 0u)) {                                      \
            (counter)--;                                                  \
        } else {                                                          \
            Ns_Log(Warning, "queue statistics inconsistency: %s"           \
                   " counter is already zero", (msg));                    \
        }                                                                 \
    } while (0)

/*
 * Collected informationof writer threads for per pool rates, necessary for
 * per pool bandwidth management.
 */
typedef struct ConnPoolInfo {
    size_t    threadSlot;
    int       currentPoolRate;
    int       deltaPercentage;
} ConnPoolInfo;

/*
 * The following structure maintains writer socket
 */
typedef struct WriterSock {
    struct WriterSock   *nextPtr;
    struct Sock         *sockPtr;
    struct SpoolerQueue *queuePtr;
    struct Conn         *connPtr;
    SpoolerState         status;
    int                  err;
    int                  refCount;
    unsigned int         flags;
    Tcl_WideInt          nsent;
    size_t               size;
    NsWriterStreamState  doStream;
    int                  fd;
    char                *headerString;
    struct ConnPool     *poolPtr;

    union {
        struct {
            struct iovec      *bufs;                 /* incoming bufs to be sent */
            int                nbufs;
            int                bufIdx;
            struct iovec       sbufs[UIO_SMALLIOV];  /* scratch bufs for handling partial sends */
            int                nsbufs;
            int                sbufIdx;
            struct iovec       preallocated_bufs[UIO_SMALLIOV];
            struct FileMap     fmap;
        } mem;

        struct {
            size_t             maxsize;
            size_t             bufsize;
            off_t              bufoffset;
            size_t             toRead;
            unsigned char     *buf;
            Ns_FileVec        *bufs;
            TCL_SIZE_T         nbufs;
            TCL_SIZE_T         currentbuf;
            Ns_Mutex           fdlock;
        } file;
    } c;

    char              *clientData;
    Ns_Time            startTime;
    int                rateLimit;
    int                currentRate;
    ConnPoolInfo      *infoPtr;
#ifdef WRITER_MEM_STATS
    int                headerbufs;
#endif
    bool               keep;
    bool               sendReady;       /* Logical driver readiness for this poll pass. */
    bool               pollRegistered;
} WriterSock;

/*
 * Async writer definitions
 */

/* Descriptor entries have process lifetime, like the writer. Each records its
 * last position in the FIFO stream under the queue mutex. Reusing a closed fd
 * preserves the entry instead of invalidating a waiting producer's pointer.
 */
typedef struct AsyncWriterFd {
    struct AsyncWriterFd *nextPtr;
    int                   fd;
    uint64_t              submitted;  /* Last FIFO position, queue-mutex protected. */
} AsyncWriterFd;

/* Private to a submitting thread; descriptor entries themselves outlive it. */
typedef struct AsyncWriterFdCache {
    size_t          count;
    size_t          mask;
    AsyncWriterFd **entries;
} AsyncWriterFdCache;

typedef struct AsyncWriter {
    Ns_Mutex      lock;        /* Lock around writer queues */
    SpoolerQueue *firstPtr;    /* List of writer threads */
    size_t        batchsize;   /* Zero disables batching. */
    Ns_Time       flushinterval;
    AsyncWriterFd *fds[64];    /* Queue-mutex protected descriptor registry. */
    AsyncWriterFd *cachedFdPtr;
    uint64_t       dequeued;   /* FIFO prefix detached under the queue mutex. */
    bool          drained;     /* Drain acknowledgement, protected by queue lock. */
    size_t        pauses;      /* Temporary drain owners, protected by queue lock. */
    Ns_AtomicUint32 drainRequested; /* Consumer control; no producer bookkeeping. */

    size_t        queued;      /* Jobs awaiting detachment, protected by the queue mutex. */
    char          completionSeparation[128]; /* Keep consumer stores off queue state. */
    uint64_t      completedCount; /* Single consumer's completed FIFO prefix. */
    Ns_AtomicUint64 completed;    /* Published only after the I/O attempt finishes. */
    char          completionTailSeparation[128];
    uint64_t      fdPositions[1024]; /* Queue-mutex protected slots for low fds. */
} AsyncWriter;

/*
 * AsyncWriteData is similar to WriterSock
 */
typedef struct AsyncWriteData {
    struct AsyncWriteData *nextPtr;
    char                  *data;
    int                    fd;
    size_t                 bufsize;
} AsyncWriteData;

/*
 * The async writer is allocated once and retained until process exit.
 * Keeping its context alive allows late shutdown logging to detect the
 * stopped queue safely and use the synchronous fallback.
 */
static AsyncWriter *asyncWriterProtected = NULL;
static Ns_AtomicUint32 asyncWriterReady;
static Ns_Tls asyncWriterFdTls;
#if defined(NS_THREAD_LOCAL)
static NS_THREAD_LOCAL AsyncWriterFdCache *asyncWriterFdCachePtr;
#endif


#define DriverGetPort(drvPtr,n) (unsigned short)PTR2INT((drvPtr)->ports.data[(n)])

/*
 * Static functions defined in this file.
 */

static Ns_ThreadProc DriverThread;
static Ns_ThreadProc SpoolerThread;
static Ns_ThreadProc WriterThread;
static Ns_ThreadProc AsyncWriterThread;

static TCL_OBJCMDPROC_T WriterListObjCmd;
static TCL_OBJCMDPROC_T WriterSizeObjCmd;
static TCL_OBJCMDPROC_T WriterStreamingObjCmd;
static TCL_OBJCMDPROC_T WriterSubmitObjCmd;
static TCL_OBJCMDPROC_T WriterSubmitFileObjCmd;

static TCL_OBJCMDPROC_T AsyncLogfileWriteObjCmd;
static TCL_OBJCMDPROC_T AsyncLogfileOpenObjCmd;
static TCL_OBJCMDPROC_T AsyncLogfileCloseObjCmd;

static Ns_HeadersEncodeProc h1_headersEncodeProc;

static Ns_ReturnCode CheckSingletonHeaderFields(Sock*sockPtr)
    NS_GNUC_NONNULL(1);

static void DeterminePeerAddrFromHeaders(Sock *sockPtr)
    NS_GNUC_NONNULL(1);

static Ns_ReturnCode DriverWriterFromObj(Tcl_Interp *interp, Tcl_Obj *driverObj,
                                         const Ns_Conn *conn, DrvWriter **wrPtrPtr)
    NS_GNUC_NONNULL(1,4);

static NS_SOCKET DriverListen(Driver *drvPtr, const char *bindaddr, unsigned short port)
    NS_GNUC_NONNULL(1,2);
static NS_DRIVER_ACCEPT_STATUS DriverAccept(Sock *sockPtr, NS_SOCKET sock)
    NS_GNUC_NONNULL(1);
static bool    DriverKeep(Sock *sockPtr)
    NS_GNUC_NONNULL(1);
static void    DriverClose(Sock *sockPtr)
    NS_GNUC_NONNULL(1);
static Ns_ReturnCode DriverInit(const char *server, const char *moduleName, const char *threadName,
                                const Ns_DriverInitData *init,
                                NsServer *servPtr, const char *section,
                                const char *bindaddrs,
                                const char *defserver)
    NS_GNUC_NONNULL(2,3,4,6,7);
static bool DriverModuleInitialized(const char *module)
    NS_GNUC_NONNULL(1);
static const ServerMap *DriverLookupHost(Tcl_DString *hostDs, Ns_Request *requestPtr, Driver *drvPtr)
    NS_GNUC_NONNULL(1,3);
static void DriverHostsFree(Driver *drvPtr)
    NS_GNUC_NONNULL(1);
static DriverAcceptOutcome DriverAcceptReadySocket(Driver *drvPtr, NS_SOCKET listenSock,
                                                   Sock **readPtrPtr, Sock **waitPtrPtr,
                                                   const Ns_Time *nowPtr)
    NS_GNUC_NONNULL(1,3,4,5);

static size_t PortsParse(Ns_DList *dlPtr, const char *listString, const char *section)
    NS_GNUC_NONNULL(1,3);
static char *PortsPrint(Tcl_DString *dsPtr, const Ns_DList *dlPtr)
    NS_GNUC_NONNULL(1,2);

static Ns_ReturnCode SockSetServer(Sock *sockPtr)
    NS_GNUC_NONNULL(1);
static SockState SockAccept(Driver *drvPtr, NS_SOCKET sock, Sock **sockPtrPtr,
                            const Ns_Time *nowPtr, void *arg,
                            unsigned long *errorCodePtr, bool *acceptedPtr)
    NS_GNUC_NONNULL(1);
static Ns_ReturnCode SockQueue(Sock *sockPtr, const Ns_Time *timePtr)
    NS_GNUC_NONNULL(1);
static Ns_ReturnCode SockQueueTry(Sock *sockPtr, const Ns_Time *timePtr, SockState *failurePtr)
    NS_GNUC_NONNULL(1,3);
static void SockDeliveryRelease(Sock *sockPtr)
    NS_GNUC_NONNULL(1);
static void SockDeliveryAcquire(Sock *sock)
    NS_GNUC_NONNULL(1);
static int SocketBufferSize(NS_SOCKET sock, int option);

static Sock *SockNew(Driver *drvPtr)
    NS_GNUC_NONNULL(1) NS_GNUC_RETURNS_NONNULL;
static void SockRelease(Sock *sockPtr, SockState reason, int err)
    NS_GNUC_NONNULL(1);
static void SockReleaseEx(Sock *sockPtr, SockState reason, int err, bool keep)
    NS_GNUC_NONNULL(1);
static inline void SockRecyclePush(Driver *drvPtr, Sock *sockPtr)
    NS_GNUC_NONNULL(1,2);
static inline Sock * SockRecyclePop(Driver *drvPtr)
    NS_GNUC_NONNULL(1);

static void  SockError(Sock *sockPtr, SockState reason, int err)
    NS_GNUC_NONNULL(1);
static void SockSendResponse(Sock *sockPtr, SockState reason, int statusCode,
                             const char *errMsg, const Ns_Set *extraHeaders)
    NS_GNUC_NONNULL(1,4);
static void  SockTrigger(NS_SOCKET sock);
static void  SockTimeout(Sock *sockPtr, const Ns_Time *nowPtr, const Ns_Time *timeout)
    NS_GNUC_NONNULL(1);
static void  SockClose(Sock *sockPtr, int keep)
    NS_GNUC_NONNULL(1);
static SockState SockRead(Sock *sockPtr, int spooler, const Ns_Time *timePtr)
    NS_GNUC_NONNULL(1);
static bool ClientHelloSni(const unsigned char *bytes, size_t length, char *hostname)
    NS_GNUC_NONNULL(1,3);

static SockState SockParse(Sock *sockPtr)
    NS_GNUC_NONNULL(1);
static void SockPoll(Sock *sockPtr, short type, PollData *pdata)
    NS_GNUC_NONNULL(1,3);
static void SockSpoolerQueue(Driver *drvPtr, Sock *sockPtr)
    NS_GNUC_NONNULL(1,2);
static void SpoolerQueueStart(SpoolerQueue *queuePtr, Ns_ThreadProc *proc)
    NS_GNUC_NONNULL(2);
static void SpoolerQueueStop(SpoolerQueue *queuePtr, const Ns_Time *timeoutPtr, const char *name)
    NS_GNUC_NONNULL(2,3);
static void PollCreate(PollData *pdata)
    NS_GNUC_NONNULL(1);
static void PollFree(PollData *pdata)
    NS_GNUC_NONNULL(1);
static void PollReset(PollData *pdata)
    NS_GNUC_NONNULL(1);
static NS_POLL_NFDS_TYPE PollSet(PollData *pdata, NS_SOCKET sock, short type, const Ns_Time *timeoutPtr)
    NS_GNUC_NONNULL(1);
static int PollWait(const PollData *pdata, int timeout)
    NS_GNUC_NONNULL(1);
static SockState ChunkedDecode(Request *reqPtr, bool update)
    NS_GNUC_NONNULL(1);
static WriterSock *WriterSockRequire(const Conn *connPtr)
    NS_GNUC_NONNULL(1);
static void WriterSockRelease(WriterSock *wrSockPtr)
    NS_GNUC_NONNULL(1);
static void AtomicQueueStatsDecr(Ns_AtomicUint32 *counterPtr, const char *label)
    NS_GNUC_NONNULL(1,2);
static SpoolerState WriterReadFromSpool(WriterSock *curPtr)
    NS_GNUC_NONNULL(1);
static SpoolerState WriterSend(WriterSock *curPtr, int *err)
    NS_GNUC_NONNULL(1,2);
static void WriterSendWake(void *arg)
    NS_GNUC_NONNULL(1);
static void HdrSanitizeValue(const char *value, Tcl_DString *out)
    NS_GNUC_NONNULL(1,2);

static Ns_ReturnCode WriterSetupStreamingMode(Conn *connPtr, const struct iovec *bufs, int nbufs, int *fdPtr)
    NS_GNUC_NONNULL(1,4);
static void WriterSockFileVecCleanup(const WriterSock *wrSockPtr)
    NS_GNUC_NONNULL(1);
static int WriterGetMemunitFromDict(Tcl_Interp *interp, Tcl_Obj *dictObj, Tcl_Obj *keyObj,
                                    const Ns_ObjvValueRange *rangePtr, Tcl_WideInt *valuePtr)
    NS_GNUC_NONNULL(1,2,3,5);

static Ns_ReturnCode AsyncWriteSynchronous(int fd, const char *buffer, size_t nbyte)
    NS_GNUC_NONNULL(2);
static void AsyncWriterRelease(AsyncWriteData *wdPtr)
    NS_GNUC_NONNULL(1);
static AsyncWriterFd *AsyncWriterFdNew(int fd);
static AsyncWriterFd *AsyncWriterFdGet(AsyncWriter *writerPtr, int fd, AsyncWriterFd *candidate)
    NS_GNUC_NONNULL(1);
static AsyncWriterFdCache *AsyncWriterFdCacheGet(void);
static void AsyncWriterFdCacheFree(void *arg);
static AsyncWriterFd *AsyncWriterFdCacheFind(AsyncWriterFdCache *cachePtr, int fd)
    NS_GNUC_NONNULL(1);
static void AsyncWriterFdCachePut(AsyncWriterFdCache *cachePtr, AsyncWriterFd *fdPtr)
    NS_GNUC_NONNULL(1,2);
static void AsyncWriterFdCacheRemember(AsyncWriterFdCache *cachePtr, AsyncWriterFd *fdPtr,
                                      AsyncWriterFd *candidate)
    NS_GNUC_NONNULL(1);
static void AsyncWriterBatchFlush(AsyncWriter *writerPtr, int fd,
                                  const char *buffer, size_t *lengthPtr, size_t *jobsPtr)
    NS_GNUC_NONNULL(1,3,4,5);
static void AsyncWriterBatchThread(SpoolerQueue *queuePtr, AsyncWriter *writerPtr)
    NS_GNUC_NONNULL(1,2);
static AsyncWriter *AsyncWriterGet(void);
static bool AsyncWriterInit(void);

static void WriteWarningRaw(const char *msg, int fd, size_t wantWrite, ssize_t written)
    NS_GNUC_NONNULL(1);
static const char *SockStateString(SockState sockState) NS_GNUC_PURE;

static Ns_ReturnCode ParseStrictContentLength(const char *s, size_t *lengthPtr)
    NS_GNUC_NONNULL(1,2);

static Ns_ReturnCode ParseRequestTransferEncoding(const char *s, bool *chunkedPtr)
    NS_GNUC_NONNULL(1,2);

static bool TransferCodingTokenEqual(const char *start, size_t len, const char *token)
    NS_GNUC_NONNULL(1,3);

static SockState EndOfHeader(Sock *sockPtr, size_t *contentOffsetPtr)
    NS_GNUC_NONNULL(1,2);


static Request *RequestNew(void)
    NS_GNUC_RETURNS_NONNULL;
static void RequestFree(Sock *sockPtr, const char *caller)
    NS_GNUC_NONNULL(1,2);
static void LogBuffer(Ns_LogSeverity severity, const char *msg, const char *buffer, size_t len)
    NS_GNUC_NONNULL(2,3);

static ServerMap *ServerMapEntryAdd(Tcl_DString *dsPtr, const char *host,
                                    NsServer *servPtr, Driver *drvPtr,
                                    NS_TLS_SSL_CTX *ctx,
                                    bool addDefaultMapEntry)
    NS_GNUC_NONNULL(1,2,3,4);

static Driver *LookupDriver(Tcl_Interp *interp, const char* protocol, const char *driverName)
    NS_GNUC_NONNULL(1,2);

static void WriterPerPoolRates(WriterSock *writePtr, Tcl_HashTable *pools)
    NS_GNUC_NONNULL(1,2);


static void BandwidthAdjustRateLimitsPerPool(WriterSock *writers, Tcl_HashTable *pools)
     NS_GNUC_NONNULL(1,2);

static int BandwidthAdjustPollForWriters(WriterSock *writers, PollData *pdata)
    NS_GNUC_NONNULL(1,2);

static int BandwidthComputeSleepTimeMs(const WriterSock *w)
    NS_GNUC_NONNULL(1);

static ConnPoolInfo *WriterGetInfoPtr(WriterSock *curPtr, Tcl_HashTable *pools)
    NS_GNUC_NONNULL(1,2);

static bool DriverIsRegisterdForServer(const Driver *drvPtr, NsServer *servPtr)
    NS_GNUC_NONNULL(1,2);

/*
 * Global variables defined in this file.
 */

Ns_LogSeverity Ns_LogTaskDebug;
Ns_LogSeverity Ns_LogRequestDebug;
Ns_LogSeverity Ns_LogConnchanDebug;
Ns_LogSeverity Ns_LogUrlspaceDebug;
Ns_LogSeverity Ns_LogTimeoutDebug;
Ns_LogSeverity Ns_LogNsSetDebug;
Ns_LogSeverity Ns_LogMemoryDebug;
/* See also Ns_LogAccessDebug defined and exported above. */

Ns_AtomicUint32 NsWriterBandwidthManagement;

static Ns_LogSeverity   WriterDebug;        /* Severity at which to log verbose debugging. */
static Ns_LogSeverity   DriverDebug;        /* Severity at which to log verbose debugging. */
static Ns_Mutex         reqLock     = NULL; /* Lock for allocated Request structure pool */
static Ns_Mutex         writerlock  = NULL; /* Lock updating streaming information in the writer */
static Request         *firstReqPtr = NULL; /* Allocated request structures kept in a pool */
static Driver          *firstDrvPtr = NULL; /* First in list of all drivers */

#define Push(x, xs) ((x)->nextPtr = (xs), (xs) = (x))

#ifdef WRITER_MEM_STATS
typedef struct WriterMemCounters {
    uint64_t writersock_new;
    uint64_t writersock_free;

    uint64_t mem_buf_array_alloc;
    uint64_t mem_buf_array_free;

    /*
     * Individually allocated body buffers referenced by c.mem.bufs[].
     * Headers and mmap-backed body entries are excluded.
     */
    uint64_t mem_iov_allocs;
    uint64_t mem_iov_frees;

    uint64_t mem_iov_bytes_allocated;
    uint64_t mem_iov_bytes_freed;

    uint64_t header_alloc;
    uint64_t header_free;

    uint64_t writer_queue_process_lock;
    uint64_t writer_queue_adopt_lock;
    uint64_t writer_queue_submit_lock;

    uint64_t writer_process_keep;
    uint64_t writer_process_keep_after_write;
    uint64_t writer_process_keep_without_write;
    uint64_t writer_process_complete;
    uint64_t writer_process_error;
} WriterMemCounters;

typedef struct WriterMemStats {
    Ns_Mutex          lock;
    WriterMemCounters counters;
} WriterMemStats;

static WriterMemStats writerMemStats;

static void
WriterMemStatsIncr(uint64_t *counterPtr)
{
    Ns_MutexLock(&writerMemStats.lock);
    (*counterPtr)++;
    Ns_MutexUnlock(&writerMemStats.lock);
}
static void
WriterMemStatsAdd(uint64_t *counterPtr, size_t incr)
{
    Ns_MutexLock(&writerMemStats.lock);
    (*counterPtr) += incr;
    Ns_MutexUnlock(&writerMemStats.lock);
}

void
NsWriterMemStatsLog(uint64_t iter)
{
    WriterMemCounters snapshot;

    Ns_MutexLock(&writerMemStats.lock);
    snapshot = writerMemStats.counters;
    Ns_MutexUnlock(&writerMemStats.lock);

Ns_Log(Notice,
       "[%lld] writer lifecycle:"
       " writersock %llu/%llu active %lld,"
       " body iov %llu/%llu active %lld,"
       " body iov bytes %llu/%llu active %lld,"
       " iov arrays %llu/%llu active %lld,"
       " headers %llu/%llu active %lld"
       " writer_queue_process_lock %lld"
       " writer_queue_adopt_lock %lld"
       " writer_queue_submit_lock %lld"
       " writer_process_keep %lld"
       " writer_process_keep_after_write %lld"
       " writer_process_keep_without_write %lld"
       " writer_process_complete %lld"
       " writer_process_error %lld"

       ,(long long)iter,

       (unsigned long long)snapshot.writersock_new,
       (unsigned long long)snapshot.writersock_free,
       (long long)snapshot.writersock_new - (long long)snapshot.writersock_free,

       (unsigned long long)snapshot.mem_iov_allocs,
       (unsigned long long)snapshot.mem_iov_frees,
       (long long)snapshot.mem_iov_allocs - (long long)snapshot.mem_iov_frees,

       (unsigned long long)snapshot.mem_iov_bytes_allocated,
       (unsigned long long)snapshot.mem_iov_bytes_freed,
       (long long)snapshot.mem_iov_bytes_allocated - (long long)snapshot.mem_iov_bytes_freed,

       (unsigned long long)snapshot.mem_buf_array_alloc,
       (unsigned long long)snapshot.mem_buf_array_free,
       (long long)snapshot.mem_buf_array_alloc - (long long)snapshot.mem_buf_array_free,

       (unsigned long long)snapshot.header_alloc,
       (unsigned long long)snapshot.header_free,
       (long long)snapshot.header_alloc - (long long)snapshot.header_free,

       (unsigned long long)snapshot.writer_queue_process_lock,
       (unsigned long long)snapshot.writer_queue_adopt_lock,
       (unsigned long long)snapshot.writer_queue_submit_lock,

       (unsigned long long)snapshot.writer_process_keep,
       (unsigned long long)snapshot.writer_process_keep_after_write,
       (unsigned long long)snapshot.writer_process_keep_without_write,
       (unsigned long long)snapshot.writer_process_complete,
       (unsigned long long)snapshot.writer_process_error
       );
}
#else
# define WriterMemStatsIncr(c)
# define WriterMemStatsAdd(c,v)
#endif /* WRITER_MEM_STATS */


/*
 *----------------------------------------------------------------------
 *
 * WriteWarningRaw --
 *
 *      Write a warning message to stderr. This function is for cases, where
 *      writing to Ns_Log can't be used (e.g. in the AsyncWriter, which is
 *      used for writing also to the system log).
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Line to stderr.
 *
 *----------------------------------------------------------------------
 */
static void
WriteWarningRaw(const char *msg, int fd, size_t wantWrite, ssize_t written)
{
    ns_fprintf(stderr, "%s: Warning: wanted to write %" PRIuz
               " bytes, wrote %ld to file descriptor %d\n",
               msg, wantWrite, (long)written, fd);
}


/*
 *----------------------------------------------------------------------
 *
 * SockStateString --
 *
 *      Return human readable names for StockState values.
 *
 * Results:
 *      string
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static const char *
SockStateString(SockState sockState)
{
    int sockStateInt = (int)sockState;
    static const char *sockStateStrings[] = {
        "SOCK_READY",
        "SOCK_MORE",
        "SOCK_SPOOL",
        "SOCK_ERROR",
        "SOCK_CLOSE",
        "SOCK_CLOSETIMEOUT",
        "SOCK_READTIMEOUT",
        "SOCK_WRITETIMEOUT",
        "SOCK_READERROR",
        "SOCK_WRITEERROR",
        "SOCK_SHUTERROR",
        "SOCK_BADREQUEST",
        "SOCK_ENTITYTOOLARGE",
        "SOCK_BADHEADER",
        "SOCK_TOOMANYHEADERS",
        "SOCK_QUEUEFULL",
        NULL
    };

    if (sockStateInt < 0) {
        sockStateInt = (- sockStateInt) + 2;
    }
    assert(sockStateInt < Ns_NrElements(sockStateStrings));
    return sockStateStrings[sockStateInt];
}


/*
 *----------------------------------------------------------------------
 *
 * NsInitDrivers --
 *
 *      Init drivers system.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

void
NsInitDrivers(void)
{
    DriverDebug = Ns_CreateLogSeverity("Debug(ns:driver)");
    WriterDebug = Ns_CreateLogSeverity("Debug(writer)");
    Ns_LogTaskDebug = Ns_CreateLogSeverity("Debug(task)");
    Ns_LogRequestDebug = Ns_CreateLogSeverity("Debug(request)");
    Ns_LogConnchanDebug = Ns_CreateLogSeverity("Debug(connchan)");
    Ns_LogUrlspaceDebug = Ns_CreateLogSeverity("Debug(urlspace)");
    Ns_LogAccessDebug = Ns_CreateLogSeverity("Debug(access)");
    Ns_LogTimeoutDebug = Ns_CreateLogSeverity("Debug(timeout)");
    Ns_LogNsSetDebug = Ns_CreateLogSeverity("Debug(nsset)");
    Ns_LogMemoryDebug = Ns_CreateLogSeverity("Debug(memory)");
    Ns_MutexInit(&contextLock);
    Ns_MutexSetName(&contextLock, "ns:driver:tls-context");
    Ns_MutexInit(&reqLock);
    Ns_MutexInit(&writerlock);
    Ns_MutexSetName2(&reqLock, "ns:driver", "requestpool");
    Ns_MutexSetName2(&writerlock, "ns:writer", "stream");
    Ns_AtomicUint32Init(&NsWriterBandwidthManagement, (uint32_t)NS_FALSE);
#ifdef WRITER_MEM_STATS
    Ns_MutexInit(&writerMemStats.lock);
#endif
}


/*
 *----------------------------------------------------------------------
 *
 * DriverModuleInitialized --
 *
 *      Check if a driver with the specified name is already initialized.
 *
 * Results:
 *      Boolean
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static bool
DriverModuleInitialized(const char *module)
{
    Driver *drvPtr;
    bool found = NS_FALSE;

    NS_NONNULL_ASSERT(module != NULL);

    for (drvPtr = firstDrvPtr; drvPtr != NULL;  drvPtr = drvPtr->nextPtr) {

        if (strcmp(drvPtr->moduleName, module) == 0) {
            found = NS_TRUE;
            Ns_Log(Notice, "Driver %s is already initialized", module);
            break;
        }
    }

    return found;
}

/*
 * NsDriverFromConfigSection --
 *
 *    Look up a driver by its configuration section path.
 *
 * Returns:
 *    Pointer to the Ns_Driver corresponding to the given section,
 *    or NULL if no driver matches.
 *
 * Side Effects:
 *    None.
 */
Ns_Driver *
NsDriverFromConfigSection(const char *section)
{
    Driver *drvPtr;

    for (drvPtr = firstDrvPtr; drvPtr != NULL;  drvPtr = drvPtr->nextPtr) {
        if (strcmp(drvPtr->path, section) == 0) {
            break;
        }
    }

    return (Ns_Driver*)drvPtr;
}

/*
 * NsDriversOfType --
 *
 *    Collect all drivers of a given type into the provided DList.
 *
 * Returns:
 *    Number of drivers appended to dlPtr (equal to dlPtr->size after call).
 *
 * Side Effects:
 *    Appends matching driver pointers to dlPtr.
 *    Caller must ensure dlPtr is initialized before reusing it.
 */
size_t
NsDriversOfType(Ns_DList *dlPtr, const char *type)
{
    Driver *drvPtr;

    for (drvPtr = firstDrvPtr; drvPtr != NULL;  drvPtr = drvPtr->nextPtr) {
        if (strcmp(drvPtr->type, type) == 0) {
            Ns_DListAppend(dlPtr, drvPtr);
        }
    }

    return dlPtr->size;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_DriverInit --
 *
 *      Initialize a driver.
 *
 * Results:
 *      NS_OK if initialized, NS_ERROR if config or other error.
 *
 * Side effects:
 *      Listen socket will be opened later in NsStartDrivers.
 *
 *----------------------------------------------------------------------
 */
Ns_ReturnCode
Ns_DriverInit(const char *server, const char *module, const Ns_DriverInitData *init)
{
    Ns_ReturnCode  status = NS_OK;
    NsServer      *servPtr = NULL;
    bool           alreadyInitialized = NS_FALSE;

    NS_NONNULL_ASSERT(module != NULL);
    NS_NONNULL_ASSERT(init != NULL);

    /*
     * If a server is provided, servPtr must be set.
     */
    if (server != NULL) {
        servPtr = NsGetServer(server);
        if (unlikely(servPtr == NULL)) {
            Ns_Log(Bug, "cannot lookup server structure for server: %s", module);
            status = NS_ERROR;
        }
    } else {
        alreadyInitialized = DriverModuleInitialized(module);
    }

    /*
     * Check versions of drivers.
     */
    if (status == NS_OK && init->version < NS_DRIVER_VERSION_4) {
        Ns_Log(Warning, "%s: driver version is too old (version %d), Version 4 is recommended",
               module, init->version);
    }
#ifdef HAVE_IPV6
    if (status == NS_OK && init->version < NS_DRIVER_VERSION_3) {
        Ns_Log(Error, "%s: driver version is too old (version %d) and does not support IPv6",
               module, init->version);
        status = NS_ERROR;
    }
#endif
    if (status == NS_OK && init->version < NS_DRIVER_VERSION_2) {
        Ns_Log(Error, "%s: version field of driver is invalid: %d",
               module, init->version);
        status = NS_ERROR;
    }

    if (!alreadyInitialized && status == NS_OK) {
        const char *section, *host, *address, *defserver;
        Ns_ConfigView configView;
        bool        noHostNameGiven;
        int         nrDrivers, result;
        TCL_SIZE_T  nrBindaddrs = 0;
        Ns_Set     *set = NULL;
        Tcl_Obj    *bindaddrsObj, **objv;
        bool        hostDuplicated = NS_FALSE;

        if (init->path != NULL) {
            section =  init->path;
            set = Ns_ConfigCreateSection(section);
        } else {
            section = Ns_ConfigSectionPath(&set, server, module, NS_SENTINEL);
        }
        assert(section != NULL);
        configView.primary = section;
        configView.fallback = init->version >= NS_DRIVER_VERSION_7 ? init->fallbackPath : NULL;

        /*
         * Determine the "defaultserver" the "hostname" / "address" for
         * binding to and/or the HTTP location string.
         */
        defserver = Ns_ConfigViewGetValue(&configView, "defaultserver");
        if (defserver == NULL) {
            TCL_SIZE_T    argc = 0;
            const char  **argv = NULL;

            if (Tcl_SplitList(NULL, nsconf.servers.string, &argc, &argv) == TCL_OK) {
                if (argc == 1) {
                    /*
                     * Just one server provided, this must be the default server
                     */
                    defserver = nsconf.servers.string;
                }
                Tcl_Free((char *) argv);
            }

        }

        address = Ns_ConfigViewString(&configView, "address", NULL);
        host = Ns_ConfigViewString(&configView, "hostname", NULL);
        noHostNameGiven = (host == NULL);

        /*
         * If the listen address was not specified, attempt to determine it
         * through a DNS lookup of the specified hostname or the server's
         * primary hostname.
         */
        if (address == NULL) {
            Tcl_DString  ds;

            Tcl_DStringInit(&ds);
            if (noHostNameGiven) {
                host = Ns_InfoHostname();
            }

            if (Ns_GetAllAddrByHost(&ds, host) == NS_TRUE) {
                address = ns_strdup(Tcl_DStringValue(&ds));
                Ns_SetUpdateSz(set, "address", 7, address, ds.length);
                Ns_Log(Notice, "no address given, obtained address '%s' from hostname %s", address, host);

            }
            Tcl_DStringFree(&ds);
        } else {
            address = ns_strdup(address);
        }

        if (address == NULL) {
            address = NS_IP_UNSPECIFIED;
            Ns_Log(Notice, "no address given, set address to unspecified address %s", address);
        }

        bindaddrsObj = Tcl_NewStringObj(address, TCL_INDEX_NONE);
        result = Tcl_ListObjGetElements(NULL, bindaddrsObj, &nrBindaddrs, &objv);
        if (result != TCL_OK || nrBindaddrs < 1 || nrBindaddrs >= MAX_LISTEN_ADDR_PER_DRIVER) {
            Ns_Fatal("%s: bindaddrs '%s' is not a valid Tcl list containing addresses (max %d)",
                     module, address, MAX_LISTEN_ADDR_PER_DRIVER);
        }

        /*
         * If the hostname was not specified and not determined by the lookup
         * above, set it to the first specified or derived IP address string.
         */
        if (host == NULL) {
            host = ns_strdup(Tcl_GetString(objv[0]));
            hostDuplicated = NS_TRUE;
        }

        if (host != NULL) {
            (void) Ns_SetIUpdateSz(set, "hostname", 8, host, TCL_INDEX_NONE);
        }

        /*
         * Get configured number of driver threads.
         */
        nrDrivers = Ns_ConfigViewIntRange(&configView, "driverthreads", 1, 1, 64);
        if (nrDrivers > 1) {
#if !defined(SO_REUSEPORT)
            Ns_Log(Warning,
                   "server %s module %s requests %d driverthreads, but is not supported by the operating system",
                   server, module, nrDrivers);
            Ns_SetUpdateSz(set, "driverthreads", 13, "1", 1);
            nrDrivers = 1;
#endif
        }

        /*
         * The common parameters are determined, create the driver thread(s)
         */
        {
            size_t      maxModuleNameLength = strlen(module) + (size_t)TCL_INTEGER_SPACE + 1u;
            char       *moduleName = ns_malloc(maxModuleNameLength);
            const char *passedDefserver = defserver != NULL ? ns_strdup(defserver) : NULL;
            int         i;

            for (i = 0; i < nrDrivers; i++) {
                snprintf(moduleName, maxModuleNameLength, "%s:%d", module, i);
                status = DriverInit(server, module, moduleName, init,
                                    servPtr, section,
                                    address,
                                    passedDefserver);
                /*if (status != NS_OK) {
                    break;
                    }*/
            }
            ns_free(moduleName);
        }

        if (hostDuplicated) {
            ns_free_const(host);
        }
    }

    return status;
}


/*
 *----------------------------------------------------------------------
 *
 * ServerMapEntryAdd --
 *
 *      Add an entry to the virtual server map. The entry consists of the
 *      value as provided by the host header field and location string,
 *      containing as well the protocol.
 *
 * Results:
 *      None
 *
 * Side effects:
 *      Potentially adding an entry to the virtual server map.
 *
 *----------------------------------------------------------------------
 */
static ServerMap *
ServerMapEntryAdd(Tcl_DString *dsPtr, const char *host,
                  NsServer *servPtr, Driver *drvPtr,
                  NS_TLS_SSL_CTX *ctx,
                  bool addDefaultMapEntry)
{
    ServerMap     *mapPtr = NULL;
    Tcl_HashEntry *hPtr;
    int            isNew;

    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(host != NULL);
    NS_NONNULL_ASSERT(servPtr != NULL);
    NS_NONNULL_ASSERT(drvPtr != NULL);

    Ns_Log(Debug, "ServerMapEntryAdd host '%s' server '%s'", host, servPtr->server);
    hPtr = Tcl_CreateHashEntry(&drvPtr->hosts, host, &isNew);
    if (isNew != 0) {
        Tcl_CreateHashEntry(&servPtr->hosts, host, &isNew);

        (void) Ns_DStringVarAppend(dsPtr, drvPtr->protocol, "://", host, NS_SENTINEL);
        mapPtr = ns_malloc(sizeof(ServerMap) + (size_t)dsPtr->length);
        if (likely(mapPtr != NULL)) {
            mapPtr->servPtr = servPtr;
            mapPtr->ctx = ctx;
            memcpy(mapPtr->location, dsPtr->string, (size_t)dsPtr->length + 1u);
            mapPtr->locationLength = dsPtr->length;

            Tcl_SetHashValue(hPtr, mapPtr);
            /*
             * Use threadName in the log entry, since this function is used as
             * well during startup, when the thread name is not part if the
             * Ns_Log entry.
             */
            Ns_Log(Notice, "%s: adding virtual host entry for host <%s> location: %s mapped to server: %s ctx %p",
                   drvPtr->threadName, host, mapPtr->location, servPtr->server, (void*)ctx);

            if (addDefaultMapEntry && drvPtr->defMapPtr == NULL) {
                drvPtr->defMapPtr = mapPtr;
            }
        }
        /*
         * Always reset the Tcl_DString
         */
        Tcl_DStringSetLength(dsPtr, 0);
    } else {
        Ns_Log(Notice, "%s: ignore duplicate virtual host entry: %s",
               drvPtr->threadName, host);
    }
    return mapPtr;
}


/*
 *----------------------------------------------------------------------
 *
 * NsDriverMapVirtualServers --
 *
 *      Map "Host:" headers for drivers not bound to physical servers.  This
 *      function has to be called at a time, when all servers are already
 *      defined such that NsGetServer(server) can succeed.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Add an entry to the virtual server map via ServerMapEntryAdd()
 *
 *----------------------------------------------------------------------
 */
void NsDriverMapVirtualServers(void)
{
    Driver        *drvPtr;
    Tcl_HashTable  serverTable;     /* names of the driver modules without duplicates */

    Tcl_InitHashTable(&serverTable, TCL_STRING_KEYS);

    for (drvPtr = firstDrvPtr; drvPtr != NULL;  drvPtr = drvPtr->nextPtr) {
        const Ns_Set *serverMapSet;
        size_t        j;
        Tcl_DString   ds, *dsPtr = &ds;
        const char   *section, *defserver, *moduleName;

        moduleName = drvPtr->moduleName;
        defserver  = drvPtr->defserver;

        /*
         * Check for a "/servers" section for this driver module.
         */
        section = Ns_ConfigSectionPath(NULL, NULL, moduleName, "servers", NS_SENTINEL);
        serverMapSet = Ns_ConfigGetSection(section);

        if (serverMapSet == NULL || Ns_SetSize(serverMapSet) == 0u) {
            /*
             * The driver module has no (or empty) ".../servers" section.
             * There is no mapping from hostname to virtual server defined.
             */
            if (drvPtr->server == NULL) {
                NsServer *servPtr = defserver != NULL ? NsGetServer(defserver) : NULL;

                /*
                 * We have a global driver module. If there is at least a
                 * default server configured, we can use this for the mapping
                 * to the default server.
                 */
                if (servPtr != NULL) {
                    Tcl_DStringInit(dsPtr);
                    (void)ServerMapEntryAdd(dsPtr, Ns_InfoHostname(), servPtr, drvPtr, NULL, NS_TRUE);
                    Tcl_DStringFree(dsPtr);
                } else {
                    /*
                     * Global driver with no valid defaultserver defined.
                     */
                    if (defserver == NULL) {
                        Ns_Fatal("%s: virtual servers configured,"
                                 " but '%s' has no defaultserver defined",
                                 moduleName, section);
                    } else {
                        Ns_Fatal("%s: virtual servers configured,"
                                 " but '%s' has invalid defaultserver defined: '%s'",
                                 moduleName, section, defserver);
                    }
                }
            } else {
                /*
                 * We have a per-server driver module. Add server map entry
                 * for Ns_InfoHostname() and drvPtr->address with and without
                 * port.
                 */
                Tcl_DString hostDString;
                ServerMap  *mapPtr;
                NsServer   *servPtr = NsGetServer(drvPtr->server);

                Tcl_DStringInit(dsPtr);
                Tcl_DStringInit(&hostDString);

                Tcl_DStringAppend(&hostDString, Ns_InfoHostname(), TCL_INDEX_NONE);
                Ns_Log(Debug, "add localhost server %s location '%s' address '%s' port %hu",
                       drvPtr->server, drvPtr->location, drvPtr->address, drvPtr->port);

                mapPtr = ServerMapEntryAdd(dsPtr, hostDString.string, servPtr, drvPtr,
                                           NULL, NS_TRUE);
                Ns_DStringPrintf(&hostDString, ":%hu", drvPtr->port);
                (void)ServerMapEntryAdd(dsPtr, hostDString.string, servPtr, drvPtr,
                                        mapPtr->ctx, NS_FALSE);

                if (drvPtr->address != NULL) {
                    Tcl_DStringSetLength(&hostDString, 0);
                    Tcl_DStringAppend(&hostDString, drvPtr->address, TCL_INDEX_NONE);

                    (void)ServerMapEntryAdd(dsPtr, hostDString.string, servPtr, drvPtr,
                                            mapPtr->ctx, NS_FALSE);
                    Ns_DStringPrintf(&hostDString, ":%hu", drvPtr->port);
                    (void)ServerMapEntryAdd(dsPtr, hostDString.string, servPtr, drvPtr,
                                            mapPtr->ctx, NS_FALSE);
                }
                Tcl_DStringFree(dsPtr);
                Tcl_DStringFree(&hostDString);
            }
            /*
             * Advance to the next driver.
             */
            continue;
        }

        /*
         * We have a ".../servers" section, the driver might be global or
         * local. It is not clear, why we need the server map for the local
         * driver, but for compatibility, we keep this.
         *
         */
        if (defserver == NULL) {
            if (drvPtr->server != NULL) {
                /*
                 * We have a local (server specific) driver.  Since the code
                 * below assumes that we have a "defserver" set, we take the
                 * actual server as defserver.
                 */
                defserver = drvPtr->server;

            } else {
                /*
                 * We have a global driver, but no defserver.
                 */
                Ns_Fatal("%s: virtual servers configured,"
                         " but '%s' has no defaultserver defined", moduleName, section);
            }
        }

        assert(defserver != NULL);

        drvPtr->defMapPtr = NULL;
        Ns_Log(Debug, "driver <%s> defserver '%s' server with set %p size %ld",
               moduleName, defserver, (const void*)serverMapSet, Ns_SetSize(serverMapSet));

        /*
         * Iterating over set of server names (keys)
         */

        Tcl_DStringInit(dsPtr);
        for (j = 0u; j < Ns_SetSize(serverMapSet); ++j) {
            const char     *server  = Ns_SetKey(serverMapSet, j);
            const char     *host    = Ns_SetValue(serverMapSet, j);
            NsServer       *servPtr;
            NS_TLS_SSL_CTX *ctx = NULL;

            Ns_Log(Debug, "... work on driver <%s> server '%s' host '%s'",
                   moduleName, server, host);
            /*
             * Perform an explicit lookup of the server.
             */
            servPtr = NsGetServer(server);
            if (servPtr == NULL) {
                Ns_Log(Error, "%s: no such server: %s", moduleName, server);
            } else {
                char       *writableHost, *end;
                const char *hostName, *portStart;
                bool        hostParsedOk;

                writableHost = ns_strdup(host);
                hostParsedOk = Ns_HttpParseHost2(writableHost, NS_TRUE, &hostName, &portStart, &end);
                if (!hostParsedOk) {
                    Ns_Log(Warning, "server map: ignore invalid server hostname: '%s'", host);
                    ns_free(writableHost);
                    continue;
                }

                if ((drvPtr->opts & NS_DRIVER_SSL) != 0u) {
                    Tcl_DString  ds1;
                    const char  *cert;

                    Tcl_DStringInit(&ds1);
                    Ns_DStringPrintf(&ds1, "ns/server/%s/module/%s",
                                     server, drvPtr->moduleName);
                    cert = Ns_ConfigGetValue(ds1.string, "certificate");

                    if (cert != NULL) {
                        int            isNew;
                        Tcl_HashEntry *hPtr;

                        hPtr = Tcl_CreateHashEntry(&serverTable, ds1.string, &isNew);

                        /*
                         * A local (server-specific) certificate is configured.
                         */
                        Ns_Log(DriverDebug, "certificate configured: server '%s' on path <%s> driver %s cert %s",
                               server, ds1.string, drvPtr->moduleName,
                               cert);

                        if (isNew == 1) {
                            /*
                             * We have already an sslCtx for this server. This
                             * entry is most likely an alternate server name.
                             */
                            if (Ns_TLS_CtxServerInit(ds1.string, NULL, 0u, NULL, &ctx) == TCL_OK) {
                                assert(ctx != NULL);
                                drvPtr->opts |= NS_DRIVER_SNI;
                                Tcl_SetHashValue(hPtr, ctx);
                            } else {
                                Ns_Log(Error, "driver nsssl: "
                                       "could not initialize OpenSSL context (section %s): %s",
                                       ds1.string, strerror(errno));
                                ctx = NULL;
                            }
                        } else {
                            /*
                             * No sslCtx found for this server. This entry is
                             * most likely an alternate server name.
                             */
                            ctx = Tcl_GetHashValue(hPtr);
                            Ns_Log(Debug, "=== reuse sslctx %p from '%s'", (void*)ctx, ds1.string);
                        }
                    }
                    Tcl_DStringFree(&ds1);
                }

                if (portStart == NULL) {
                    Tcl_DString hostDString;
                    size_t      pNum;
                    TCL_SIZE_T  prefixLength;
                    /*
                     * The provided host entry does NOT contain a port.
                     *
                     * Add the provided entry to the virtual server map only,
                     * when the configured port is the default port for the
                     * protocol.
                     */
                    if (drvPtr->port == drvPtr->defport) {
                        (void)ServerMapEntryAdd(dsPtr, host, servPtr, drvPtr, ctx,
                                                (bool)STREQ(defserver, server));
                    }

                    /*
                     * Auto-add all configured ports: Add always entries with
                     * all the explicitly configured ports of the driver.
                     */
                    Tcl_DStringInit(&hostDString);
                    Tcl_DStringAppend(&hostDString, host, TCL_INDEX_NONE);
                    prefixLength = hostDString.length;

                    for (pNum = 0u; pNum < drvPtr->ports.size; pNum ++) {
                        unsigned short port = DriverGetPort(drvPtr, pNum);

                        (void)Ns_DStringPrintf(&hostDString, ":%hu", port);

                        (void)ServerMapEntryAdd(dsPtr, hostDString.string, servPtr, drvPtr, ctx,
                                                (bool)STREQ(defserver, server));
                        Tcl_DStringSetLength(&hostDString, prefixLength);
                    }

                    Tcl_DStringFree(&hostDString);
                } else {
                    /*
                     * The provided host entry does contain a port.
                     */
                    unsigned short providedPort = (unsigned short)strtol(portStart, NULL, 10);

                    /*
                     * In case, the provided port is equal to the default
                     * port of the driver, make sure that we have an entry
                     * without the port.
                     */
                    if (providedPort == drvPtr->defport) {
                        /*
                         * The parser removes the closing bracket from a
                         * literal and points hostName inside the brackets.
                         * Restore it while keeping the port delimiter NUL.
                         */
                        if (writableHost[0] == '[') {
                            writableHost[portStart - writableHost - 2] = ']';
                            hostName = writableHost;
                        }
                        (void)ServerMapEntryAdd(dsPtr, hostName, servPtr, drvPtr, ctx,
                                                (bool)STREQ(defserver, server));
                    }

#if defined(ADD_ONLY_ENTRIES_WITH_CONFIGURED_PORTS_TO_HOSTS)
                    {
                        size_t pNum;
                        bool   entryAdded = NS_FALSE;

                        /*
                         * In case, the provided port is equal to one of the
                         * configured ports of the driver, add an entry.
                         */
                        for (pNum = 0u; pNum < drvPtr->ports.size && !entryAdded; pNum ++) {
                            unsigned short port = DriverGetPort(drvPtr, pNum);

                            if (providedPort == port) {
                                (void)ServerMapEntryAdd(dsPtr, host, servPtr, drvPtr, ctx,
                                                        (bool)STREQ(defserver, server));
                                entryAdded = NS_TRUE;
                            }
                        }
                        if (!entryAdded) {
                            Ns_Log(Warning, "%s: driver is not listening on port %hu; "
                                   "virtual host entry %s ignored",
                                   moduleName, providedPort, host);
                        }
                    }
#else
                    /*
                     * Add entry with port no matter if we are listening or
                     * not on this port.
                     */
                    (void)ServerMapEntryAdd(dsPtr, host, servPtr, drvPtr, ctx,
                                            (bool)STREQ(defserver, server));
#endif
                }
                ns_free(writableHost);
            }
        }
        Tcl_DStringFree(dsPtr);

        if (drvPtr->defMapPtr == NULL) {
            ns_fprintf(stderr, "--- Server Map: ---\n");
            Ns_SetPrint(NULL, serverMapSet);
            Ns_Fatal("%s: default server '%s' not defined in '%s'", moduleName, defserver, section);
        }
    }
    Tcl_DeleteHashTable(&serverTable);
}

/*
 *----------------------------------------------------------------------
 *
 * PortsParse --
 *
 *      Parse the configured ports string and check, if it is a valid list and
 *      contains values feasible to be used as ports, In case the values are
 *      valid, add these to the provided Ns_DList structure.
 *
 * Results:
 *      Number of added ports.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static size_t
PortsParse(Ns_DList *dlPtr, const char *listString, const char *section)
{
    NS_NONNULL_ASSERT(dlPtr != NULL);
    NS_NONNULL_ASSERT(section != NULL);

    if (listString != NULL) {
        int        result;
        TCL_SIZE_T nrPorts, i;
        Tcl_Obj  **objv, *portsObj = Tcl_NewStringObj(listString, TCL_INDEX_NONE);

        Tcl_IncrRefCount(portsObj);
        result = Tcl_ListObjGetElements(NULL, portsObj, &nrPorts, &objv);
        if (result != TCL_OK) {
            Ns_Fatal("specified ports for %s invalid: %s", section, listString);
        }
        for (i= 0; i < nrPorts; i++) {
            int portValue = 0;

            result = Tcl_GetIntFromObj(NULL, objv[i], &portValue);
            if (result == TCL_OK) {
                if (portValue > 65535 || portValue < 0) {
                    Ns_Fatal("specified ports for %s invalid: value %d out of range (0..65535)",
                             section, portValue);
                }
                Ns_DListAppend(dlPtr, INT2PTR(portValue));
            }
        }
        Tcl_DecrRefCount(portsObj);
    }
    return dlPtr->size;
}

/*
 *----------------------------------------------------------------------
 *
 * PortsPrint --
 *
 *      Print the configured ports to the Tcl_DString provided in the first
 *      argument.
 *
 * Results:
 *      String content of the Tcl_DString.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static char *
PortsPrint(Tcl_DString *dsPtr, const Ns_DList *dlPtr)
{
    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(dlPtr != NULL);

    if (dlPtr->size > 0) {
        size_t i;

        for ( i= 0; i < dlPtr->size; i++) {
            Ns_DStringPrintf(dsPtr, "%hu ", (unsigned short)PTR2INT(dlPtr->data[i]));
        }
        Tcl_DStringSetLength(dsPtr, dsPtr->length - 1);
    }
    return dsPtr->string;
}


/*
 *----------------------------------------------------------------------
 *
 * DriverInit --
 *
 *      Helper function of Ns_DriverInit. This function actually allocates and
 *      initialized the driver structure.
 *
 * Results:
 *      returns always NS_OK
 *
 * Side effects:
 *      Listen socket will be opened later in NsStartDrivers.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
DriverInit(const char *server, const char *moduleName, const char *threadName,
           const Ns_DriverInitData *init,
           NsServer *servPtr, const char *section,
           const char *bindaddrs, const char *defserver)
{
    const char     *defproto;
    Driver         *drvPtr;
    DrvWriter      *wrPtr;
    DrvSpooler     *spPtr;
    int             i;
    unsigned short  defport;
    const Ns_ConfigView configView = {
        .primary = section,
        .fallback = init->version >= NS_DRIVER_VERSION_7 ? init->fallbackPath : NULL
    };

    NS_NONNULL_ASSERT(threadName != NULL);
    NS_NONNULL_ASSERT(init != NULL);
    NS_NONNULL_ASSERT(section != NULL);
    NS_NONNULL_ASSERT(bindaddrs != NULL);

    /*
     * Set the protocol and port defaults.
     */
    if (init->protocol != NULL) {
        defproto = init->protocol;
        defport = init->defaultPort;
    } else {
        defproto = "unknown";
        defport = 0u;
    }
    Ns_Log(DriverDebug, "DriverInit server <%s> threadName %s default proto %s default port %hu",
           server, threadName, defproto, defport);

    /*
     * Allocate a new driver instance and set configurable parameters.
     */

    drvPtr = ns_calloc(1u, sizeof(Driver));
    /*
     * Only the driver accepts sockets, but other threads can release
     * them. The count limits admission and does not publish socket data.
     */
    Ns_AtomicUint32Init(&drvPtr->queuesize, 0u);
    Ns_AtomicUint64Init(&drvPtr->stats.received, 0u);

    Ns_MutexInit(&drvPtr->lock);
    Ns_MutexSetName2(&drvPtr->lock, "ns:drv", threadName);
    Ns_CondInit(&drvPtr->cond);

    Ns_MutexInit(&drvPtr->spooler.lock);
    Ns_MutexSetName2(&drvPtr->spooler.lock, "ns:drv:spool", threadName);
    Ns_AtomicUint32Init(&drvPtr->spooler.stats.queued, 0u);
    Ns_AtomicUint32Init(&drvPtr->spooler.stats.reading, 0u);
    Ns_AtomicUint32Init(&drvPtr->spooler.stats.waiting, 0u);

    Ns_MutexInit(&drvPtr->writer.lock);
    Ns_MutexSetName2(&drvPtr->writer.lock, "ns:drv:writer", threadName);
    Ns_AtomicUint32Init(&drvPtr->writer.stats.queued, 0u);
    Ns_AtomicUint32Init(&drvPtr->writer.stats.writing, 0u);

    if (ns_sockpair(drvPtr->trigger) != 0) {
        // @infer-ignore MEMORY_LEAK_C
        Ns_Fatal("ns_sockpair() failed: %s", ns_sockstrerror(ns_sockerrno));
    }

    Ns_Log(DriverDebug, "DriverInit %s set server '%s' defserver %s %p",
           moduleName, server, defserver, (const void*)defserver);

    drvPtr->server         = server;
    drvPtr->type           = init->name;
    drvPtr->moduleName     = ns_strdup(moduleName);
    drvPtr->threadName     = ns_strdup(threadName);
    drvPtr->defserver      = defserver;
    drvPtr->listenProc     = init->listenProc;
    drvPtr->acceptProc     = init->acceptProc;
    drvPtr->recvProc       = init->recvProc;
    drvPtr->sendProc       = init->sendProc;
    drvPtr->sendFileProc   = init->sendFileProc;
    drvPtr->keepProc       = init->keepProc;
    drvPtr->requestProc    = init->requestProc;
    drvPtr->closeProc      = init->closeProc;
    drvPtr->clientInitProc = init->clientInitProc;
    drvPtr->arg            = init->arg;
    drvPtr->opts           = init->opts;
    if (init->version >= NS_DRIVER_VERSION_5) {
        drvPtr->connInfoProc   = init->connInfoProc;
        drvPtr->libraryVersion = init->libraryVersion;
    }
    if (init->version >= NS_DRIVER_VERSION_6) {
        drvPtr->driverThreadProc   = init->driverThreadProc;
        drvPtr->headersEncodeProc  = init->headersEncodeProc;
        drvPtr->clientcertInfoProc = init->clientcertInfoProc;
    }
    if (init->version >= NS_DRIVER_VERSION_7) {
        drvPtr->sendReadyProc  = init->sendReadyProc;
        drvPtr->sendCancelProc = init->sendCancelProc;
    }
    if (init->version >= NS_DRIVER_VERSION_8) {
        drvPtr->sendWaitProc = init->sendWaitProc;
    }

    drvPtr->servPtr        = servPtr;
    drvPtr->defport        = defport;
    drvPtr->path           = ns_strdup(section);
    drvPtr->fallbackPath   = configView.fallback != NULL ? ns_strdup(configView.fallback) : NULL;

    drvPtr->bufsize        = (size_t)Ns_ConfigViewMemUnitRange(&configView, "bufsize", "16kB", (Tcl_WideInt)16384, 1024, INT_MAX);
    drvPtr->maxinput       = Ns_ConfigViewMemUnitRange(&configView, "maxinput", "1MB", (Tcl_WideInt)1024*1024, 1024, LLONG_MAX);
    drvPtr->maxupload      = Ns_ConfigViewMemUnitRange(&configView, "maxupload", "0MB", 0, 0, (Tcl_WideInt)drvPtr->maxinput);
    drvPtr->readahead      = Ns_ConfigViewMemUnitRange(&configView, "readahead", NULL, (Tcl_WideInt)drvPtr->bufsize,
                                                   (Tcl_WideInt)drvPtr->bufsize, drvPtr->maxinput);

    drvPtr->maxline        = (int)Ns_ConfigViewMemUnitRange(&configView, "maxline", "8kB", (Tcl_WideInt)8192, 512, INT_MAX);
    drvPtr->maxheaders     = Ns_ConfigViewIntRange(&configView, "maxheaders",    128,   8, INT_MAX);
    drvPtr->maxqueuesize   = Ns_ConfigViewIntRange(&configView, "maxqueuesize", 1024,   1, INT_MAX);

    Ns_ConfigViewTimeUnitRange(&configView, "sendwait",
                           "30s", 1, 0, INT_MAX, 0, &drvPtr->sendwait);
    Ns_ConfigViewTimeUnitRange(&configView, "recvwait",
                           "30s", 1, 0, INT_MAX, 0, &drvPtr->recvwait);
    Ns_ConfigViewTimeUnitRange(&configView, "closewait",
                           "2s", 0, 0, INT_MAX, 0, &drvPtr->closewait);
    Ns_ConfigViewTimeUnitRange(&configView, "keepwait",
                           "5s", 0, 0, INT_MAX, 0, &drvPtr->keepwait);

    drvPtr->backlog        = Ns_ConfigViewIntRange(&configView, "backlog",         nsconf.listenbacklog, 1, INT_MAX);
    drvPtr->driverthreads  = Ns_ConfigViewIntRange(&configView, "driverthreads",   1,   1, 32);
    drvPtr->reuseport      = Ns_ConfigViewBool(&configView,     "reuseport",       NS_FALSE);
    drvPtr->acceptsize     = Ns_ConfigViewIntRange(&configView, "acceptsize",      drvPtr->backlog, 1, INT_MAX);
    drvPtr->sockacceptlog  = Ns_ConfigViewIntRange(&configView, "sockacceptlog",   nsconf.sockacceptlog, 2, drvPtr->backlog);

    drvPtr->keepmaxuploadsize   = (size_t)Ns_ConfigViewMemUnitRange(&configView, "keepalivemaxuploadsize",
                                                                "0MB", (Tcl_WideInt)0, 0, INT_MAX);
    drvPtr->keepmaxdownloadsize = (size_t)Ns_ConfigViewMemUnitRange(&configView, "keepalivemaxdownloadsize",
                                                                "0MB", (Tcl_WideInt)0, 0, INT_MAX);
    drvPtr->recvTimeout = drvPtr->recvwait;
    drvPtr->sockRcvBufSize = -1;
    drvPtr->sockSndBufSize = -1;

    drvPtr->nextPtr = firstDrvPtr;
    firstDrvPtr = drvPtr;

    Tcl_InitHashTable(&drvPtr->hosts, TCL_STRING_KEYS);
    Ns_DListInit(&drvPtr->ports);

    if (drvPtr->driverthreads > 1) {
#if !defined(SO_REUSEPORT)
        drvPtr->driverthreads = 1;
        drvPtr->reuseport = NS_FALSE;
#else
        /*
         * When driver threads > 1, "reuseport" has to be active.
         */
        drvPtr->reuseport = NS_TRUE;
#endif
    }
    if (drvPtr->reuseport) {
        /*
         * Reuseport was specified
         */
#if !defined(SO_REUSEPORT)
        Ns_Log(Warning,
               "parameter %s reuseport was specified, but is not supported by the operating system",
               section);
        drvPtr->reuseport = NS_FALSE;
#endif
    }

    drvPtr->uploadpath = ns_strcopy(Ns_ConfigViewString(&configView, "uploadpath", nsconf.tmpDir));

    /*
     * If activated, "maxupload" has to be at least "readahead" bytes. Tell
     * the user in case the config values are overruled.
     */
    if ((drvPtr->maxupload > 0) &&
        (drvPtr->maxupload < drvPtr->readahead)) {
        Ns_Log(Warning,
               "parameter %s maxupload % " TCL_LL_MODIFIER
               "d invalid; can be either 0 or must be >= %" TCL_LL_MODIFIER
               "d (size of readahead)",
               section, drvPtr->maxupload, drvPtr->readahead);
        drvPtr->maxupload = drvPtr->readahead;
    }

    /*
     * Determine the port and then set the HTTP location string either
     * as specified in the configuration file or constructed from the
     * protocol, hostname and port.
     */
    drvPtr->protocol     = ns_strdup(defproto);
    drvPtr->address      = ns_strdup(bindaddrs);

    /*
     * Get list of ports and keep the first port extra in drvPtr->port for the
     * time being.
     */
    i = (int)PortsParse(&drvPtr->ports, Ns_ConfigViewGetValue(&configView, "port"), section);
    if (i == 0) {
        Ns_DListAppend(&drvPtr->ports, INT2PTR(defport));
    }
    drvPtr->port = DriverGetPort(drvPtr, 0);

    /*
     * The externally visible port can differ from the listening port,
     * for example when the driver runs behind container port mapping or
     * network address translation. By default, advertise the local port.
     */
    drvPtr->port_ext =
        (unsigned short)Ns_ConfigViewIntRange(&configView,"port_ext",
                                          (int)drvPtr->port, 1, UINT16_MAX);

    /*
     * Get the configured "location" value.
     */
    drvPtr->location = Ns_NullIfEmpty(Ns_ConfigViewString(&configView, "location", ""));
    if (drvPtr->location != NULL && (strstr(drvPtr->location, "://") != NULL)) {
        ssize_t locationLength = (ssize_t)strlen(drvPtr->location);
        drvPtr->location = ns_strncopy(drvPtr->location, locationLength);
        drvPtr->locationLength = locationLength;
    }

    /*
     * Add driver specific extra headers.
     */
    drvPtr->extraHeaders = Ns_ConfigViewSet(&configView, "extraheaders", NULL);

    /*
     * Check if upload spooler threads are enabled.
     */
    spPtr = &drvPtr->spooler;
    spPtr->threads = Ns_ConfigViewIntRange(&configView, "spoolerthreads", 0, 0, 32);

    if (spPtr->threads > 0) {
        Ns_Log(Notice, "%s: enable %d spooler thread(s) "
               "for uploads >= %" TCL_LL_MODIFIER "d bytes", threadName,
               spPtr->threads, drvPtr->readahead);

        for (i = 0; i < spPtr->threads; i++) {
            SpoolerQueue *queuePtr = ns_calloc(1u, sizeof(SpoolerQueue));
            char          buffer[100];

            snprintf(buffer, sizeof(buffer), "ns:driver:spooler:%s:%d", threadName, i);
            Ns_MutexSetName2(&queuePtr->lock, buffer, "queue");
            Ns_CondInit(&queuePtr->cond);
            Ns_AtomicUint32Init(&queuePtr->wakePending, 0u);
            queuePtr->id = i;
            queuePtr->threadName = drvPtr->threadName;
            Push(queuePtr, spPtr->firstPtr);
        }
    } else {
        Ns_Log(Notice, "%s: enable %d spooler thread(s) ",
               threadName, spPtr->threads);
    }

    /*
     * Enable writer threads
     */

    wrPtr = &drvPtr->writer;
    wrPtr->threads = Ns_ConfigViewIntRange(&configView, "writerthreads", 0, 0, 32);

    if (wrPtr->threads > 0) {
        wrPtr->writersize = (size_t)Ns_ConfigViewMemUnitRange(&configView, "writersize", "1MB",
                                                          (Tcl_WideInt)1024*1024, 1024, INT_MAX);
        wrPtr->bufsize = (size_t)Ns_ConfigViewMemUnitRange(&configView, "writerbufsize", "32kB",
                                                       (Tcl_WideInt)32768, 512, INT_MAX);
        wrPtr->rateLimit = Ns_ConfigViewIntRange(&configView, "writerratelimit", 0, 0, INT_MAX);
        wrPtr->doStream = Ns_ConfigViewBool(&configView, "writerstreaming", NS_FALSE)
            ? NS_WRITER_STREAM_ACTIVE : NS_WRITER_STREAM_NONE;
        Ns_Log(Notice, "%s: enable %d writer thread(s) "
               "for downloads >= %" PRIdz " bytes, bufsize=%" PRIdz " bytes, HTML streaming %d",
               threadName, wrPtr->threads, wrPtr->writersize, wrPtr->bufsize, wrPtr->doStream);

        for (i = 0; i < wrPtr->threads; i++) {
            SpoolerQueue *queuePtr = ns_calloc(1u, sizeof(SpoolerQueue));
            char          buffer[100];

            snprintf(buffer, sizeof(buffer), "ns:driver:writer:%s:%d", threadName, i);
            Ns_MutexSetName2(&queuePtr->lock, buffer, "queue");
            Ns_CondInit(&queuePtr->cond);
            Ns_AtomicUint32Init(&queuePtr->wakePending, 0u);
            queuePtr->id = i;
            queuePtr->threadName = drvPtr->threadName;
            Push(queuePtr, wrPtr->firstPtr);
        }
    } else {
        Ns_Log(Notice, "%s: enable %d writer thread(s) ",
               threadName, wrPtr->threads);
    }

    return NS_OK;
}


/*
 *----------------------------------------------------------------------
 *
 * NsStartDrivers --
 *
 *      Listen on all driver address/ports and start the DriverThread.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      See DriverThread.
 *
 *----------------------------------------------------------------------
 */
void
NsStartDrivers(void)
{
    Driver *drvPtr;

    /*
     * Signal and wait for each driver to start.
     */
    for (drvPtr = firstDrvPtr; drvPtr != NULL;  drvPtr = drvPtr->nextPtr) {

        if (drvPtr->port == 0u) {
            /*
             * Don't start a driver having the first port zero.
             */
            continue;
        }

        Ns_ThreadCreate(drvPtr->driverThreadProc != NULL
                        ? drvPtr->driverThreadProc
                        : DriverThread,
                        drvPtr, 0, &drvPtr->thread);
        Ns_MutexLock(&drvPtr->lock);
        while ((drvPtr->flags & NS_DRIVER_THREAD_READY) == 0u) {
            Ns_CondWait(&drvPtr->cond, &drvPtr->lock);
        }
        /*if ((drvPtr->flags & NS_DRIVER_THREAD_FAILED)) {
          status = NS_ERROR;
          }*/
        Ns_MutexUnlock(&drvPtr->lock);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * NsStopDrivers --
 *
 *      Publish the server shutdown deadline and ask the drivers to stop.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      DriverThread will close listen sockets and then exit after all
 *      outstanding connections are complete and closed.
 *
 *----------------------------------------------------------------------
 */

void
NsStopDrivers(const Ns_Time *deadlinePtr)
{
    Driver *drvPtr;

    for (drvPtr = firstDrvPtr; drvPtr != NULL;  drvPtr = drvPtr->nextPtr) {
        if ((drvPtr->flags & NS_DRIVER_THREAD_STARTED)) {
            Ns_MutexLock(&drvPtr->lock);
            Ns_GetTime(&drvPtr->shutdownStarted);
            drvPtr->shutdownDeadline = *deadlinePtr;
            drvPtr->flags |= NS_DRIVER_THREAD_SHUTDOWN;
            Ns_CondBroadcast(&drvPtr->cond);
            Ns_MutexUnlock(&drvPtr->lock);
            SockTrigger(drvPtr->trigger[1]);
            Ns_Log(Notice, "[driver:%s]: stopping", drvPtr->threadName);
        }
    }

    /* Publish the driver stop before waiting for the async log writer. */
    NsAsyncWriterQueueDisable(NS_TRUE);
}


/*
 *----------------------------------------------------------------------
 *
 * NsStopSpoolers --
 *
 *      Trigger the SpoolerThreads associated with driver threads to
 *      shutdown. This effects the "writer" and "spooler" threads.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Associated queues are stopped.
 *
 *----------------------------------------------------------------------
 */

void
NsStopSpoolers(void)
{
    const Driver *drvPtr;

    Ns_Log(Notice, "driver: stopping writer and spooler threads");

    for (drvPtr = firstDrvPtr; drvPtr != NULL;  drvPtr = drvPtr->nextPtr) {
        if ((drvPtr->flags & NS_DRIVER_THREAD_STARTED)) {
            Ns_Time        timeout;
            const Ns_Time *shutdownTime = &nsconf.shutdowntimeout;

            Ns_GetTime(&timeout);
            Ns_IncrTime(&timeout, shutdownTime->sec, shutdownTime->usec);
            SpoolerQueueStop(drvPtr->writer.firstPtr, &timeout, "writer");
            SpoolerQueueStop(drvPtr->spooler.firstPtr, &timeout, "spooler");
        }
    }
}

/*
 *----------------------------------------------------------------------
 *
 * DriverIsRegisterdForServer --
 *
 *      Determine if a given network driver is registered for a specific
 *      server instance. A driver is considered registered if:
 *        1. It is bound directly to that server
 *        2. It specifies this server as its default
 *        3. It is a global driver and the server appears in the
 *           module's "servers" configuration subsection.
 *
 * Results:
 *      Returns NS_TRUE if the driver applies to the given server,
 *      NS_FALSE otherwise.
 *
 * Side Effects:
 *      None (aside potential debug output)
 *
 *----------------------------------------------------------------------
 */
static bool
DriverIsRegisterdForServer(const Driver *drvPtr, NsServer *servPtr)
{
    NS_NONNULL_ASSERT(drvPtr != NULL);
    NS_NONNULL_ASSERT(servPtr != NULL);

    if (drvPtr->servPtr == servPtr || (drvPtr->defserver != NULL && STREQ(drvPtr->defserver, servPtr->server))) {
        Ns_Log(Debug, "drv %s is per server or the default for %s", drvPtr->moduleName, servPtr->server);
        return NS_TRUE;
    }

    if (drvPtr->servPtr == NULL) {
        /*
         * This is a global driver, check for a "/servers" section
         * for this module.
         */
        const char *section = Ns_ConfigSectionPath(NULL, NULL, drvPtr->moduleName, "servers", NS_SENTINEL);
        Ns_Set *serverMapSet = Ns_ConfigGetSection(section);

        if (serverMapSet != NULL && Ns_SetSize(serverMapSet) > 0u) {
            if (Ns_SetFind(serverMapSet, servPtr->server) != -1) {
                Ns_Log(Debug, "drv %s is global, %s is registered", drvPtr->moduleName, servPtr->server);
                return NS_TRUE;
            }
        }
    }
    return NS_FALSE;
}

/*
 *----------------------------------------------------------------------
 *
 * DriverInfoObjCmd --
 *
 *      Implements "ns_driver info". Returns public info of all initialized
 *      drivers.  Subcommand of NsTclDriverObjCmd.
 *
 * Results:
 *      Standard Tcl Result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
DriverInfoObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int         result = TCL_OK;
    NsServer   *servPtr = NULL;
    Ns_ObjvSpec opts[] = {
        {"-server", Ns_ObjvServer, &servPtr,   NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (Ns_ParseObjv(opts, NULL, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        const Driver *drvPtr;
        Tcl_Obj      *resultObj = Tcl_NewListObj(0, NULL);
        Tcl_HashTable driverNames;     /* names of the driver modules without duplicates */

        Tcl_InitHashTable(&driverNames, TCL_STRING_KEYS);

        /*
         * Iterate over all network driver modules, not necessarily all driver
         * threads.
         */
        for (drvPtr = firstDrvPtr; drvPtr != NULL;  drvPtr = drvPtr->nextPtr) {
            int isNew = 0;

            if (servPtr != NULL && !DriverIsRegisterdForServer(drvPtr, servPtr)) {
                continue;
            }

            (void)Tcl_CreateHashEntry(&driverNames, drvPtr->moduleName, &isNew);
            if (isNew == 1) {
                Tcl_Obj *listObj = Tcl_NewListObj(0, NULL);

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_module));
                Tcl_ListObjAppendElement(interp, listObj, Tcl_NewStringObj(drvPtr->moduleName, TCL_INDEX_NONE));

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_type));
                Tcl_ListObjAppendElement(interp, listObj, Tcl_NewStringObj(drvPtr->type, TCL_INDEX_NONE));

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_server));
                Tcl_ListObjAppendElement(interp, listObj, NsStringObj(drvPtr->server));

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_location));
                Tcl_ListObjAppendElement(interp, listObj, NsStringObj(drvPtr->location));

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_address));
                Tcl_ListObjAppendElement(interp, listObj, Tcl_NewStringObj(drvPtr->address, TCL_INDEX_NONE));

                {Tcl_DString ds;
                    Tcl_DStringInit(&ds);
                    PortsPrint(&ds, &drvPtr->ports);
                    Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_port));
                    Tcl_ListObjAppendElement(interp, listObj, Tcl_NewStringObj(ds.string, ds.length));
                    Tcl_DStringFree(&ds);
                }

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_defaultport));
                Tcl_ListObjAppendElement(interp, listObj, Tcl_NewIntObj(drvPtr->defport));

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_protocol));
                Tcl_ListObjAppendElement(interp, listObj, Tcl_NewStringObj(drvPtr->protocol, TCL_INDEX_NONE));

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_sendwait));
                Tcl_ListObjAppendElement(interp, listObj, Ns_TclNewTimeObj(&drvPtr->sendwait));

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_recvwait));
                Tcl_ListObjAppendElement(interp, listObj, Ns_TclNewTimeObj(&drvPtr->recvwait));

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_recvbufsize));
                Tcl_ListObjAppendElement(interp, listObj, Tcl_NewIntObj(drvPtr->sockRcvBufSize));

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_sendbufsize));
                Tcl_ListObjAppendElement(interp, listObj, Tcl_NewIntObj(drvPtr->sockSndBufSize));

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_extraheaders));
                if (drvPtr->extraHeaders != NULL) {
                    Tcl_DString ds;

                    Tcl_DStringInit(&ds);
                    Ns_DStringAppendSet(&ds, drvPtr->extraHeaders);
                    Tcl_ListObjAppendElement(interp, listObj, Tcl_NewStringObj(ds.string, ds.length));
                    Tcl_DStringFree(&ds);
                } else {
                    Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_EMPTY));
                }
                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_libraryversion));
                Tcl_ListObjAppendElement(interp, listObj, NsStringObj(drvPtr->libraryVersion));

                Tcl_ListObjAppendElement(interp, resultObj, listObj);
            }
        }
        Tcl_SetObjResult(interp, resultObj);
        Tcl_DeleteHashTable(&driverNames);
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * DriverStatsObjCmd --
 *
 *      Implements "ns_driver stats". Returns statistics of all drivers.
 *      Subcommand of NsTclDriverObjCmd.
 *
 * Results:
 *      Standard Tcl Result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
DriverStatsObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int         result = TCL_OK;
    NsServer   *servPtr = NULL;
    Ns_ObjvSpec opts[] = {
        {"-server", Ns_ObjvServer, &servPtr,   NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (Ns_ParseObjv(opts, NULL, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        Driver  *drvPtr;
        Tcl_Obj *resultObj = Tcl_NewListObj(0, NULL);

        /*
         * Iterate over all drivers and collect results.
         */
        for (drvPtr = firstDrvPtr; drvPtr != NULL;  drvPtr = drvPtr->nextPtr) {
            Tcl_Obj *listObj;

            if (servPtr != NULL && !DriverIsRegisterdForServer(drvPtr, servPtr)) {
                continue;
            }
            listObj = Tcl_NewListObj(0, NULL);

            Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_thread));
            Tcl_ListObjAppendElement(interp, listObj, Tcl_NewStringObj(drvPtr->threadName, TCL_INDEX_NONE));

            Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_module));
            Tcl_ListObjAppendElement(interp, listObj, Tcl_NewStringObj(drvPtr->moduleName, TCL_INDEX_NONE));

            Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_received));
            Tcl_ListObjAppendElement(interp, listObj,
                                     Tcl_NewWideIntObj((Tcl_WideInt)Ns_AtomicUint64LoadRelaxed(&drvPtr->stats.received)));

            Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_spooled));
            Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj(drvPtr->stats.spooled));

            Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_partial));
            Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj(drvPtr->stats.partial));

            Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_errors));
            Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj(drvPtr->stats.errors));

            Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_waiting));
            Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj((Tcl_WideInt)drvPtr->stats.waiting));

            Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_reading));
            Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj((Tcl_WideInt)drvPtr->stats.reading));

            Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_closing));
            Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj((Tcl_WideInt)drvPtr->stats.closing));

            Tcl_ListObjAppendElement(interp, resultObj, listObj);
        }
        Tcl_SetObjResult(interp, resultObj);
    }

    return result;
}

#ifdef NS_DRIVER_QUEUES
/*
 *----------------------------------------------------------------------
 *
 * DriverQueuesObjCmd --
 *
 *      Implements "ns_driver queues".  Return current queue gauges for
 *      network driver infrastructure.
 *
 *      The command reports one class of queue state per invocation.  The
 *      selected queue class is specified by the required argument "driver",
 *      "spooler", or "writer":
 *
 *        driver   - sockets currently on the driver thread's local retry,
 *                   read/keepalive, and closewait lists.
 *
 *        spooler  - sockets currently queued for upload spooler threads,
 *                   being read by spooler threads, or waiting in spooler
 *                   threads for queueing into a connection pool.
 *
 *        writer   - writer jobs currently queued for writer threads or
 *                   actively handled by writer threads.
 *
 *      These values are current gauges, not cumulative counters.  They are
 *      intended for overload diagnostics and complement "ns_driver stats",
 *      which includes cumulative driver counters as well as selected current
 *      driver-thread gauges.
 *
 * Results:
 *      Standard Tcl result.  On success, the interpreter result is a list
 *      containing one dictionary-style list per matching driver.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
DriverQueuesObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int         result = TCL_OK, queue = 1u;
    NsServer   *servPtr = NULL;
    enum {
        DriverQueue  = 1u,
        SpoolerQueue = 2u,
        WriterQueue  = 3u,
    };
    static Ns_ObjvTable queues[] = {
        {"driver",  DriverQueue},
        {"spooler", SpoolerQueue},
        {"writer",  WriterQueue},
        {NULL, 0u}
    };
    Ns_ObjvSpec opts[] = {
        {"-server", Ns_ObjvServer, &servPtr,   NULL},
        {NULL, NULL, NULL, NULL}
    };
    Ns_ObjvSpec args[] = {
        {"queue", Ns_ObjvIndex,  &queue,  queues},
        {NULL, NULL, NULL, NULL}
    };

    if (Ns_ParseObjv(opts, args, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        Driver  *drvPtr;
        Tcl_Obj *resultObj = Tcl_NewListObj(0, NULL);

        /*
         * Iterate over all drivers and collect results.
         */
        for (drvPtr = firstDrvPtr; drvPtr != NULL;  drvPtr = drvPtr->nextPtr) {
            Tcl_Obj *listObj;

            if (servPtr != NULL && !DriverIsRegisterdForServer(drvPtr, servPtr)) {
                continue;
            }

            /*
             * Don't report figures, if the correcponding threads are not
             * configured.
             */
            switch (queue) {
            case DriverQueue:
                break;

            case SpoolerQueue:
                if (drvPtr->spooler.threads == 0u) {
                    continue;
                }
                break;

            case WriterQueue:
                if (drvPtr->writer.threads == 0u) {
                    continue;
                }
                break;
            }

            listObj = Tcl_NewListObj(0, NULL);

            Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_thread));
            Tcl_ListObjAppendElement(interp, listObj, Tcl_NewStringObj(drvPtr->threadName, TCL_INDEX_NONE));

            Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_module));
            Tcl_ListObjAppendElement(interp, listObj, Tcl_NewStringObj(drvPtr->moduleName, TCL_INDEX_NONE));

            switch (queue) {
            case DriverQueue:
                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_waiting));
                Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj((Tcl_WideInt)drvPtr->stats.waiting));

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_reading));
                Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj((Tcl_WideInt)drvPtr->stats.reading));

                Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_closing));
                Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj((Tcl_WideInt)drvPtr->stats.closing));
                break;

            case SpoolerQueue:
                if (drvPtr->spooler.threads > 0) {
                    uint32_t queued = Ns_AtomicUint32LoadRelaxed(&drvPtr->spooler.stats.queued);
                    uint32_t waiting = Ns_AtomicUint32LoadRelaxed(&drvPtr->spooler.stats.waiting);
                    uint32_t reading = Ns_AtomicUint32LoadRelaxed(&drvPtr->spooler.stats.reading);

                    Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_queued));
                    Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj((Tcl_WideInt)queued));

                    Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_waiting));
                    Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj((Tcl_WideInt)waiting));

                    Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_reading));
                    Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj((Tcl_WideInt)reading));
                }
                break;

            case WriterQueue:
                if (drvPtr->writer.threads > 0) {
                    uint32_t queued = Ns_AtomicUint32LoadRelaxed(&drvPtr->writer.stats.queued);
                    uint32_t writing = Ns_AtomicUint32LoadRelaxed(&drvPtr->writer.stats.writing);

                    Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_queued));
                    Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj((Tcl_WideInt)queued));

                    Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_writing));
                    Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj((Tcl_WideInt)writing));
                }
            }

            Tcl_ListObjAppendElement(interp, resultObj, listObj);
        }
        Tcl_SetObjResult(interp, resultObj);
    }

    return result;
}
#endif /* NS_DRIVER_QUEUES */

/*
 *----------------------------------------------------------------------
 *
 * DriverThreadsObjCmd --
 *
 *      Implements "ns_driver threads". Returns the names of driver threads
 *
 * Results:
 *      Standard Tcl Result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
DriverThreadsObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int         result = TCL_OK;
    NsServer   *servPtr = NULL;
    Ns_ObjvSpec opts[] = {
        {"-server", Ns_ObjvServer, &servPtr,   NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (Ns_ParseObjv(opts, NULL, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        const Driver *drvPtr;
        Tcl_Obj      *resultObj = Tcl_NewListObj(0, NULL);

        /*
         * Iterate over all drivers and collect results.
         */
        for (drvPtr = firstDrvPtr; drvPtr != NULL;  drvPtr = drvPtr->nextPtr) {
            if (servPtr != NULL && !DriverIsRegisterdForServer(drvPtr, servPtr)) {
                continue;
            }
            Tcl_ListObjAppendElement(interp, resultObj, Tcl_NewStringObj(drvPtr->threadName, TCL_INDEX_NONE));
        }
        Tcl_SetObjResult(interp, resultObj);
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * DriverNamesObjCmd --
 *
 *      Implements "ns_driver names". Returns the names of drivers.
 *
 * Results:
 *      Standard Tcl Result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
DriverNamesObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int         result = TCL_OK;
    NsServer   *servPtr = NULL;
    Ns_ObjvSpec opts[] = {
        {"-server", Ns_ObjvServer, &servPtr,   NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (Ns_ParseObjv(opts, NULL, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        const Driver *drvPtr;
        Tcl_Obj      *resultObj = Tcl_NewListObj(0, NULL);
        Tcl_HashTable driverNames;     /* names of the drivers without duplicates */

        Tcl_InitHashTable(&driverNames, TCL_STRING_KEYS);

        /*
         * Iterate over all drivers and collect results.
         */
        for (drvPtr = firstDrvPtr; drvPtr != NULL;  drvPtr = drvPtr->nextPtr) {
            int isNew = 0;

            if (servPtr != NULL && !DriverIsRegisterdForServer(drvPtr, servPtr)) {
                continue;
            }
            (void)Tcl_CreateHashEntry(&driverNames, drvPtr->moduleName, &isNew);
            if (isNew == 1) {
                Tcl_ListObjAppendElement(interp, resultObj, Tcl_NewStringObj(drvPtr->moduleName, TCL_INDEX_NONE));
            }
        }
        Tcl_SetObjResult(interp, resultObj);
        Tcl_DeleteHashTable(&driverNames);
    }

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * NsTclDriverObjCmd -
 *
 *      Implements "ns_driver". Give information about drivers.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
int
NsTclDriverObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    const Ns_SubCmdSpec subcmds[] = {
        {"info",       DriverInfoObjCmd},
        {"names",      DriverNamesObjCmd},
#ifdef NS_DRIVER_QUEUES
        {"queues",     DriverQueuesObjCmd},
#endif
        {"stats",      DriverStatsObjCmd},
        {"threads",    DriverThreadsObjCmd},
        {NULL, NULL}
    };

    return Ns_SubcmdObjv(subcmds, clientData, interp, objc, objv);
}

/*
 *----------------------------------------------------------------------
 *
 * NsWakeupDriver --
 *
 *      Wake up the associated DriverThread.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      The poll waiting for this trigger will be interrupted.
 *
 *----------------------------------------------------------------------
 */
void
NsWakeupDriver(const Driver *drvPtr) {
    NS_NONNULL_ASSERT(drvPtr != NULL);
    SockTrigger(drvPtr->trigger[1]);
}

/*
 *----------------------------------------------------------------------
 *
 * DriverHostsFree --
 *
 *      Release the virtual-host mappings owned by a Driver. The caller
 *      must ensure that all driver threads have stopped and that no
 *      request can still perform a host lookup through this Driver,
 *      either directly or through another driver's provider pointer.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Frees the ServerMap values stored in drvPtr->hosts and deletes
 *      the hash table.
 *
 *----------------------------------------------------------------------
 */
static void
DriverHostsFree(Driver *drvPtr)
{
    Tcl_HashEntry *hPtr;
    Tcl_HashSearch search;

    hPtr = Tcl_FirstHashEntry(&drvPtr->hosts, &search);
    while (hPtr != NULL) {
        ns_free(Tcl_GetHashValue(hPtr));
        Tcl_DeleteHashEntry(hPtr);
        hPtr = Tcl_NextHashEntry(&search);
    }

    Tcl_DeleteHashTable(&drvPtr->hosts);
}

/*
 *----------------------------------------------------------------------
 *
 * NsWaitDriversShutdown --
 *
 *      Wait for exit of DriverThread.  This callback is invoked later
 *      by the timed shutdown thread.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Driver threads are joined and trigger pipes are closed. When all
 *      drivers stop successfully, their virtual-host mappings are freed.
 *      On shutdown timeout, the mappings are retained until process exit.
 *
 *----------------------------------------------------------------------
 */
void
NsWaitDriversShutdown(const Ns_Time *toPtr)
{
    Driver       *drvPtr;
    Ns_ReturnCode status = NS_OK;

    for (drvPtr = firstDrvPtr; drvPtr != NULL; drvPtr = drvPtr->nextPtr) {
        Ns_ReturnCode driverStatus = NS_OK;

        if ((drvPtr->flags & NS_DRIVER_THREAD_STARTED) == 0u) {
            continue;
        }

        Ns_MutexLock(&drvPtr->lock);
        while ((drvPtr->flags & NS_DRIVER_THREAD_STOPPED) == 0u
               && driverStatus == NS_OK) {
            driverStatus = Ns_CondTimedWait(&drvPtr->cond, &drvPtr->lock, toPtr);
        }
        /* A stop notification can coincide with the timed wait expiring. */
        if ((drvPtr->flags & NS_DRIVER_THREAD_STOPPED) != 0u) {
            driverStatus = NS_OK;
        }
        if ((drvPtr->flags & NS_DRIVER_THREAD_DEFERRED_CLEANUP) != 0u) {
            status = NS_ERROR;
        }
        Ns_MutexUnlock(&drvPtr->lock);

        if (driverStatus != NS_OK) {
            Ns_Log(Warning, "[driver:%s]: %s",
                   drvPtr->threadName,
                   driverStatus == NS_TIMEOUT
                   ? "shutdown timeout"
                   : "shutdown wait failed");
            status = NS_ERROR;
        } else {
            Ns_Log(Notice, "[driver:%s]: stopped", drvPtr->threadName);
            Ns_ThreadJoin(&drvPtr->thread, NULL);
            drvPtr->thread = NULL;
        }
    }

    /*
     * Driver host mappings may be shared indirectly through provider.
     * Destroy them only after every driver has completed its graceful
     * drain and its thread has been joined.
     *
     * On timeout or deferred cleanup, retain all mappings until process
     * termination: a driver or an outstanding request may still use them.
     */
    if (status == NS_OK) {
        for (drvPtr = firstDrvPtr;
             drvPtr != NULL;
             drvPtr = drvPtr->nextPtr) {
            DriverHostsFree(drvPtr);
        }
    }
}

/*
 *----------------------------------------------------------------------
 *
 * NsGetRequest --
 *
 *      Return the request buffer, reading it if necessary (i.e., if not an
 *      async read-ahead connection). This function is called at the start of
 *      connection processing.
 * Results:
 *      Pointer to Request structure or NULL on error.
 *
 * Side effects:
 *      May wait for content to arrive if necessary.
 *
 *----------------------------------------------------------------------
 */
Request *
NsGetRequest(Sock *sockPtr, const Ns_Time *nowPtr)
{
    Request *reqPtr;

    NS_NONNULL_ASSERT(sockPtr != NULL);

    /*
     * The underlying "Request" structure is allocated by RequestNew(), which
     * must be called for the "sockPtr" prior to calling this
     * function. "reqPtr" should be NULL just in error cases.
     */
    reqPtr = sockPtr->reqPtr;

    if (likely(reqPtr != NULL)) {

        if (likely(reqPtr->request.line != NULL)) {
            Ns_Log(DriverDebug, "NsGetRequest got the pre-parsed request <%s> from the driver",
                   reqPtr->request.line);

        } else if (sockPtr->drvPtr->requestProc == NULL) {
            /*
             * Non-HTTP driver can send the drvPtr->requestProc to perform
             * their own request handling.
             */
            SockState status;

            Ns_Log(DriverDebug, "NsGetRequest has to read+parse the request");
            /*
             * We have no parsed request so far. So, do it now.
             */
            do {
                Ns_Log(DriverDebug, "NsGetRequest calls SockRead");
                status = SockRead(sockPtr, 0, nowPtr);
            } while (status == SOCK_MORE);

            /*
             * If anything went wrong, clean the request provided by
             * SockRead() and flag the error by returning NULL.
             */
            if (status != SOCK_READY) {
                if (sockPtr->reqPtr != NULL) {
                    RequestFree(sockPtr, "NsGetRequest");
                }
                reqPtr = NULL;
            }
        } else {
            Ns_Log(DriverDebug, "NsGetRequest found driver specific request Proc, "
                   "probably from a non-HTTP driver");
        }
    } else {
        Ns_Log(DriverDebug, "NsGetRequest has reqPtr NULL");
    }

    return reqPtr;
}


/*
 *----------------------------------------------------------------------
 *
 * NsSockClose --
 *
 *      Return a connection to the DriverThread for closing or keepalive.
 *      "keep" might be NS_TRUE/NS_FALSE or -1 if undecided.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Socket may be reused by a keepalive connection.
 *
 *----------------------------------------------------------------------
 */

void
NsSockClose(Sock *sockPtr, int keep)
{
    Driver *drvPtr;
    bool    trigger = NS_FALSE;

    NS_NONNULL_ASSERT(sockPtr != NULL);
    drvPtr = sockPtr->drvPtr;

    /*Ns_Log(Notice,
           "NsSockClose sockPtr %p (%d) keep %d deliveryRefs %u",
           (void *)sockPtr, ((Ns_Sock *)sockPtr)->sock, keep,
           NsSockDeliveryRefs((Ns_Sock *)sockPtr));*/

    SockClose(sockPtr, keep);
    /*
     * Free the request, unless it is from a non-HTTP driver (who might not
     * fill out the request structure).
     */
    if (sockPtr->reqPtr != NULL) {
        RequestFree(sockPtr, "NsSockClose");
    }

    /*
     * The connection or writer delivery context has completed. From this
     * point onward it will no longer access the socket or invoke driver
     * operations. Transfer the socket back to the driver close machinery.
     */
    if ((sockPtr->flags & NS_CONN_DELIVERY_TRACKED) != 0u) {
        assert((sockPtr->drvPtr->opts & NS_DRIVER_QUIC) != 0u);
        SockDeliveryRelease(sockPtr);
    }

    Ns_MutexLock(&drvPtr->lock);
    if (drvPtr->closePtr == NULL) {
        trigger = NS_TRUE;
    }
    sockPtr->nextPtr = drvPtr->closePtr;
    drvPtr->closePtr = sockPtr;
    Ns_MutexUnlock(&drvPtr->lock);

    if (trigger) {
        SockTrigger(drvPtr->trigger[1]);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * SocketBufferSize --
 *
 *      Return the effective send or receive buffer size of the specified
 *      socket.
 *
 * Results:
 *      The value reported by getsockopt(), or -1 on error.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
SocketBufferSize(NS_SOCKET sock, int option)
{
    int       value = -1;
    socklen_t length = (socklen_t)sizeof(value);

    if (getsockopt(sock, SOL_SOCKET, option,
                   (void *)&value, &length) != 0) {
        value = -1;
    }
    return value;
}
/*
 *----------------------------------------------------------------------
 *
 * NsDriverBindAddresses --
 *
 *   Bind all configured (address * port) combinations for a driver and
 *   populate the driver's listener socket array.
 *
 *   The driver's "address" field is expected to contain a Tcl list of one or
 *   more local bind addresses (e.g., "127.0.0.1 ::1"). For each address in
 *   that list and each port configured in drvPtr->ports, this function calls
 *   DriverListen(drvPtr, addr, port). Every successful bind/listen returns an
 *   NS_SOCKET which is stored consecutively into drvPtr->listenfd[0..n-1],
 *   up to MAX_LISTEN_ADDR_PER_DRIVER.
 *
 *   Failed binds are skipped; the function continues with remaining
 *   address/port pairs.
 *
 *   Capacity: If the Cartesian product (#addresses * #ports) exceeds
 *   MAX_LISTEN_ADDR_PER_DRIVER, only the first capacity-many successful binds
 *   are retained and a Warning is logged suggesting to raise the macro if
 *   needed.
 *
 * Returns:
 *   The number of successful binds/listens (i.e., the number of valid entries
 *   written into drvPtr->listenfd starting at index 0).
 *
 * Side effects:
 *   Modifies drvPtr->listenfd; the caller is responsible for closing any
 *   previously-open listener sockets and clearing the array if this is a
 *   re-bind.
 *
 *----------------------------------------------------------------------
 */
TCL_SIZE_T
NsDriverBindAddresses(Driver *drvPtr)
{
    Tcl_Obj    *bindaddrsObj, **objv;
    TCL_SIZE_T  i, nAddrs = 0, nElems = 0;
    int         result;

    NS_NONNULL_ASSERT(drvPtr != NULL);

    bindaddrsObj = Tcl_NewStringObj(drvPtr->address, TCL_INDEX_NONE);
    Tcl_IncrRefCount(bindaddrsObj);

    result = Tcl_ListObjGetElements(NULL, bindaddrsObj, &nElems, &objv);
    /* Was OK at startup; still must be OK. */
    assert(result == TCL_OK);

    if (result == TCL_OK) {
        TCL_SIZE_T nOk    = 0;
        TCL_SIZE_T nBinds = (TCL_SIZE_T)nElems * (TCL_SIZE_T)drvPtr->ports.size;

        /* Bind all configured addresses. */
        for (i = 0; i < nElems && nAddrs < (TCL_SIZE_T)MAX_LISTEN_ADDR_PER_DRIVER; i++) {
            size_t      pNum;
            const char *addr = Tcl_GetString(objv[i]);

            /* Bind all configured ports for this address. */
            for (pNum = 0;
                 pNum < drvPtr->ports.size && nAddrs < (TCL_SIZE_T)MAX_LISTEN_ADDR_PER_DRIVER;
                 pNum++) {
                NS_SOCKET      s;
                unsigned short port = DriverGetPort(drvPtr, pNum);

                if (port == 0) {
                    continue;
                }

                Ns_Log(Debug, "DriverThread: %p (%s/%s) try to bind '%s' port %hu [%zu]",
                       (void*)drvPtr, drvPtr->moduleName, drvPtr->threadName,
                       addr, port, pNum);

                s = DriverListen(drvPtr, addr, port);

                if (likely(s != NS_INVALID_SOCKET)) {
                    if (nAddrs == 0) {
                        drvPtr->sockRcvBufSize = SocketBufferSize(s, SO_RCVBUF);
                        drvPtr->sockSndBufSize = SocketBufferSize(s, SO_SNDBUF);
                    }
                    drvPtr->listenfd[nAddrs++] = s;
                    nOk++;
                    if (*addr == '/') {
                        Ns_Log(Notice, "%s listening on unix:%s", drvPtr->threadName, addr);
                    } else {
                        const char *transport = (drvPtr->opts & NS_DRIVER_UDP) != 0u ? "UDP" : "TCP";
                        bool ipv6 = strchr(addr, ':') != NULL;

                        Ns_Log(Notice, "%s listening on %s%s%s:%hu (%s)",
                               drvPtr->threadName, ipv6 ? "[" : "", addr,
                               ipv6 ? "]" : "", port, transport);
                    }
                } else if (ns_sockerrno == EALREADY) {
                    /*
                     * Soft-skip (e.g. 0.0.0.0 is covered by a dual-stack [::]
                     * bind).  Count as success for reporting, but do not
                     * store an fd.
                     */
                    nOk++;
                } else {
                    /* Optionally log per-failure here. */
                }
            }
        }

        /* Provide warning for binding failures. */
        if (nOk > 0 && nOk < nBinds) {
            Ns_Log(Warning, "could only bind to %" PRITcl_Size
                   " out of %" PRITcl_Size " addresses", nOk, nBinds);
        }

        if (nAddrs == (TCL_SIZE_T)MAX_LISTEN_ADDR_PER_DRIVER
            && (size_t)nElems * drvPtr->ports.size > MAX_LISTEN_ADDR_PER_DRIVER) {
            Ns_Log(Warning, "bind array full: capacity=%d; consider increasing MAX_LISTEN_ADDR_PER_DRIVER",
                   MAX_LISTEN_ADDR_PER_DRIVER);
        }
    }

    Tcl_DecrRefCount(bindaddrsObj);
    return nAddrs;
}

/*
 *----------------------------------------------------------------------
 *
 * NsDriverStartSpoolers --
 *
 *      Start the background spooler and writer threads associated with
 *      the given driver. Each queue's first entry is passed to its
 *      corresponding thread function.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Creates and launches the driver's spooler and writer threads.
 *
 *----------------------------------------------------------------------
 */
void NsDriverStartSpoolers(Driver *drvPtr) {
    if (drvPtr->spooler.firstPtr != NULL) {
        SpoolerQueueStart(drvPtr->spooler.firstPtr, SpoolerThread);
    }
    if (drvPtr->writer.firstPtr != NULL) {
        SpoolerQueueStart(drvPtr->writer.firstPtr, WriterThread);
    }
}


/*
 *----------------------------------------------------------------------
 *
 * DriverListen --
 *
 *      Open a listening socket for accepting connections.
 *
 * Results:
 *      File description of socket, or NS_INVALID_SOCKET on error.
 *
 * Side effects:
 *      Depends on driver.
 *
 *----------------------------------------------------------------------
 */
static NS_SOCKET
DriverListen(Driver *drvPtr, const char *bindaddr, unsigned short port)
{
    NS_SOCKET sock;

    NS_NONNULL_ASSERT(drvPtr != NULL);
    NS_NONNULL_ASSERT(bindaddr != NULL);

    sock = (*drvPtr->listenProc)((Ns_Driver *) drvPtr,
                                 bindaddr,
                                 port,
                                 drvPtr->backlog,
                                 drvPtr->reuseport);
    if (sock == NS_INVALID_SOCKET) {
        if (ns_sockerrno != EALREADY) {
            Ns_Log(Error, "%s: failed to listen on [%s]:%d: %s",
                   drvPtr->threadName, bindaddr, port,
                   ns_sockstrerror(ns_sockerrno));
        } else {
            /* optional: could be Debug here, since Ns_SockBind already logged Notice */
            Ns_Log(Debug, "%s: bind on [%s]:%d skipped (covered by dual-stack wildcard)",
                   drvPtr->threadName, bindaddr, port);
        }
    }

    return sock;
}


/*
 *----------------------------------------------------------------------
 *
 * DriverAccept --
 *
 *      Accept a new socket. It will be in nonblocking mode.
 *
 * Results:
 *      _ACCEPT:       a socket was accepted, poll for data
 *      _ACCEPT_DATA:  a socket was accepted, data present, read immediately
 *                     if in async mode, defer reading to connection thread
 *      _ACCEPT_QUEUE: a socket was accepted, queue immediately
 *      _ACCEPT_ERROR: no socket was accepted
 *
 * Side effects:
 *      Depends on driver.
 *
 *----------------------------------------------------------------------
 */
static NS_DRIVER_ACCEPT_STATUS
DriverAccept(Sock *sockPtr, NS_SOCKET sock)
{
    socklen_t n = (socklen_t)sizeof(struct NS_SOCKADDR_STORAGE);

    NS_NONNULL_ASSERT(sockPtr != NULL);

    return (*sockPtr->drvPtr->acceptProc)((Ns_Sock *) sockPtr,
                                          sock,
                                          (struct sockaddr *) &(sockPtr->sa), &n);
}


/*
 *----------------------------------------------------------------------
 *
 * NsDriverRecv --
 *
 *      Read data from the socket into the given vector of buffers.
 *
 * Results:
 *      Number of bytes read, or -1 on error.
 *
 * Side effects:
 *      Depends on driver.
 *
 *----------------------------------------------------------------------
 */

ssize_t
NsDriverRecv(Sock *sockPtr, struct iovec *bufs, int nbufs, Ns_Time *timeoutPtr)
{
    ssize_t       result;
    const Driver *drvPtr;

    NS_NONNULL_ASSERT(sockPtr != NULL);

    drvPtr = sockPtr->drvPtr;
    sockPtr->recvErrorReported = NS_FALSE;

    if (likely(drvPtr->recvProc != NULL)) {
        result = (*drvPtr->recvProc)((Ns_Sock *) sockPtr, bufs, nbufs, timeoutPtr, 0u);
    } else {
        Ns_Log(Warning, "driver: no recvProc registered for driver %s", drvPtr->threadName);
        result = -1;
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * NsSockPeerAborted --
 *
 *      Check whether the last failed send on the socket was caused by the
 *      peer going away (connection reset or aborted, or broken pipe).
 *
 * Results:
 *      NS_TRUE when the recorded send error is a peer abort.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

bool
NsSockPeerAborted(const Sock *sockPtr)
{
    int  sockErrno = 0;
    bool result = NS_FALSE;

    NS_NONNULL_ASSERT(sockPtr != NULL);

    if (sockPtr->sendErrno != 0u
        && Ns_ErrorCodeGetErrno(sockPtr->sendErrno, &sockErrno)) {
        result = (sockErrno == NS_ECONNRESET
                  || sockErrno == NS_ECONNABORTED
                  || sockErrno == EPIPE);
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * NsConnPeerAborted --
 *
 *      Check whether the client of the connection went away while the
 *      response was being sent. Works also after the socket was released
 *      by Ns_ConnClose(), which records the result.
 *
 * Results:
 *      NS_TRUE when the client disconnected during sending.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

bool
NsConnPeerAborted(const Conn *connPtr)
{
    NS_NONNULL_ASSERT(connPtr != NULL);

    return connPtr->peerAborted
        || (connPtr->sockPtr != NULL && NsSockPeerAborted(connPtr->sockPtr));
}


/*
 *----------------------------------------------------------------------
 *
 * NsDriverSend --
 *
 *      Write a vector of buffers to the socket via the driver callback.
 *      May not send all of the data.
 *
 * Results:
 *      Number of bytes written or -1 on error.
 *      May return 0 (zero) when socket is not writable.
 *
 * Side effects:
 *      Depends on the driver.
 *
 *----------------------------------------------------------------------
 */

ssize_t
NsDriverSend(Sock *sockPtr, const struct iovec *bufs, int nbufs, unsigned int flags)
{
    ssize_t       sent = -1;
    const Driver *drvPtr;

    NS_NONNULL_ASSERT(sockPtr != NULL);

    drvPtr = sockPtr->drvPtr;

    NS_NONNULL_ASSERT(drvPtr != NULL);

    if (likely(drvPtr->sendProc != NULL)) {
        sockPtr->sendCount ++;
        sent = (*drvPtr->sendProc)((Ns_Sock *) sockPtr, bufs, nbufs, flags);
        if (unlikely(sent == -1)) {
            if (sockPtr->sendErrno == 0) {
                int       sockErr;
                socklen_t len = (socklen_t)sizeof(sockErr);

                if (getsockopt(sockPtr->sock, SOL_SOCKET, SO_ERROR, (void *)&sockErr, &len) != -1) {
                    Ns_Log(Warning, "NsDriverSend: sock(%d) getsockopt returns errno %d for driver %s",
                           sockPtr->sock, sockErr, drvPtr->threadName);
                    sockPtr->sendErrno = (unsigned long)sockErr;
                }
            } else {
                char           errorBuffer[256];
                int            sockErrno = 0;
                unsigned long  errorCode = sockPtr->sendErrno;

                if (Ns_ErrorCodeGetErrno(errorCode, &sockErrno)) {
                    Ns_Log(NsSockPeerAborted(sockPtr) ? Ns_LogRequestDebug : Warning,
                           "NsDriverSend: send on socket %d via driver %s failed: "
                           "%s (%s; error 0x%.8lx)",
                           sockPtr->sock,
                           drvPtr->threadName,
                           NsPosixErrorCodeName(sockErrno),
                           Ns_ErrorString(errorCode, errorBuffer, sizeof(errorBuffer)),
                           errorCode);
                } else {
                    Ns_Log(Warning,
                           "NsDriverSend: send on socket %d via driver %s failed: "
                           "%s (OpenSSL error 0x%.8lx)",
                           sockPtr->sock,
                           drvPtr->threadName,
                           Ns_ErrorString(errorCode, errorBuffer, sizeof(errorBuffer)),
                           errorCode);
                }
            }
        }
    } else {
        Ns_Log(Warning, "no sendProc registered for driver %s", drvPtr->threadName);
    }

    return sent;
}


/*
 *----------------------------------------------------------------------
 *
 * NsDriverSendWait --
 *
 *      Wait for capacity after a nonblocking driver send made no progress.
 *      Multiplexed transports provide a logical per-stream wait; other
 *      drivers retain the socket-writability wait. timeoutPtr is relative,
 *      or NULL for an indefinite wait. Only blocking callers use this helper.
 *
 * Results:
 *      NS_OK when a send can be retried, NS_TIMEOUT on expiry, or NS_ERROR.
 *
 * Side effects:
 *      May suspend the calling thread. The driver callback sets the socket
 *      send error on failure.
 *
 *----------------------------------------------------------------------
 */
Ns_ReturnCode
NsDriverSendWait(Sock *sockPtr, const Ns_Time *timeoutPtr)
{
    const Driver *drvPtr;

    NS_NONNULL_ASSERT(sockPtr != NULL);
    drvPtr = sockPtr->drvPtr;
    NS_NONNULL_ASSERT(drvPtr != NULL);

    if (drvPtr->sendWaitProc != NULL) {
        return (*drvPtr->sendWaitProc)((Ns_Sock *)sockPtr, timeoutPtr);
    } else {
        Ns_ReturnCode status;

        status = Ns_SockTimedWait(sockPtr->sock, (unsigned int)NS_SOCK_WRITE,
                                  timeoutPtr);
        if (status == NS_ERROR && sockPtr->sendErrno == 0u) {
            /*
             * The wait failed without a send error being recorded. When the
             * socket has a pending error or the peer hung up, record it, so
             * that callers can tell a client disconnect from other failures.
             */
            int       sockErr = 0;
            socklen_t len = (socklen_t)sizeof(sockErr);

            if (getsockopt(sockPtr->sock, SOL_SOCKET, SO_ERROR,
                           (void *)&sockErr, &len) == 0 && sockErr != 0) {
                sockPtr->sendErrno = (unsigned long)sockErr;
            } else {
                struct pollfd pfd;

                pfd.fd = sockPtr->sock;
                pfd.events = (short)POLLOUT;
                pfd.revents = 0;
                if (ns_poll(&pfd, (NS_POLL_NFDS_TYPE)1, 0) > 0
                    && (pfd.revents & (POLLHUP|POLLERR)) != 0) {
                    sockPtr->sendErrno = (unsigned long)EPIPE;
                }
            }
        }
        return status;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * NsDriverSendFile --
 *
 *      Write a vector of file buffers to the socket via the driver
 *      callback.
 *
 * Results:
 *      Number of bytes written, -1 on error.
 *      May not send all the data.
 *
 * Side effects:
 *      May block on disk read.
 *
 *----------------------------------------------------------------------
 */

ssize_t
NsDriverSendFile(Sock *sockPtr, Ns_FileVec *bufs, int nbufs, unsigned int flags)
{
    ssize_t       sent;
    const Driver *drvPtr;

    NS_NONNULL_ASSERT(sockPtr != NULL);
    NS_NONNULL_ASSERT(bufs != NULL);

    drvPtr = sockPtr->drvPtr;

    NS_NONNULL_ASSERT(drvPtr != NULL);

    if (drvPtr->sendFileProc != NULL) {
        sent = (*drvPtr->sendFileProc)((Ns_Sock *)sockPtr, bufs, nbufs, flags);
    } else {
        sent = Ns_SockSendFileBufs((Ns_Sock *)sockPtr, bufs, nbufs, flags);
    }

    return sent;
}

/*
 *----------------------------------------------------------------------
 *
 * NsDriverEncodeResponseHeaders --
 *
 *      Encode response headers using the encoder registered by the
 *      socket's driver. When the driver provides no protocol-specific
 *      encoder, use the default HTTP/1 encoder.
 *
 *      The HTTP version and status code are supplied explicitly so this
 *      function can be used both for normal connection responses and
 *      for responses generated directly by the driver without an
 *      Ns_Conn.
 *
 * Results:
 *      NS_TRUE when the response headers were encoded successfully;
 *      otherwise NS_FALSE.
 *
 * Side effects:
 *      Protocol-dependent. The encoder may append serialized headers to
 *      out_obj or store an encoded header block in driver-specific
 *      socket state. When out_len is non-NULL, it is updated by the
 *      selected encoder.
 *
 *----------------------------------------------------------------------
 */
bool
NsDriverEncodeResponseHeaders(Sock *sockPtr, double httpVersion, int statusCode,
                              const Ns_Set *headers,
                              void *out_obj, size_t *out_len)
{
    const Driver         *drvPtr = sockPtr->drvPtr;
    Ns_HeadersEncodeProc *encodeProc;

    encodeProc = drvPtr->headersEncodeProc != NULL
        ? drvPtr->headersEncodeProc
        : h1_headersEncodeProc;

    return encodeProc((Ns_Sock*)sockPtr, httpVersion, statusCode, headers, out_obj, out_len);
}


/*
 *----------------------------------------------------------------------
 *
 * DriverKeep --
 *
 *      Can the given socket be kept open in the hopes that another
 *      request will arrive before the keepwait timeout expires?
 *
 * Results:
 *      NS_TRUE if the socket is OK for keepalive, NS_FALSE if this is not possible.
 *
 * Side effects:
 *      Depends on driver.
 *
 *----------------------------------------------------------------------
 */
static bool
DriverKeep(Sock *sockPtr)
{
    Ns_DriverKeepProc *keepProc;
    bool              result;

    NS_NONNULL_ASSERT(sockPtr != NULL);

    keepProc = sockPtr->drvPtr->keepProc;
    if (keepProc == NULL)  {
        result = NS_FALSE;
    } else {
        result = (keepProc)((Ns_Sock *) sockPtr);
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * DriverClose --
 *
 *      Close the given socket.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Depends on driver.
 *
 *----------------------------------------------------------------------
 */
static void
DriverClose(Sock *sockPtr)
{
    NS_NONNULL_ASSERT(sockPtr != NULL);
    /*fprintf(stderr, "##### DriverClose (%d)\n", sockPtr->sock);*/
    (*sockPtr->drvPtr->closeProc)((Ns_Sock *) sockPtr);
}

static Ns_ReturnCode
EnsureRunningCB(void *hashValue, const void *UNUSED(ctx))
{
    NsEnsureRunningConnectionThreads(hashValue, NULL);
    return NS_OK;
}


/*
 *----------------------------------------------------------------------
 *
 * DriverCloseSockList --
 *
 *      Close and release all sockets on a driver-owned socket list.
 *
 *      This helper is used during driver-thread shutdown for sockets that
 *      are still present on local driver lists such as the read, wait, or
 *      close lists.  These sockets have already been accepted and may carry
 *      driver-private state in sock->arg.  For example, the SSL driver stores
 *      an NssslSockCtx there, which owns the OpenSSL SSL object.
 *
 *      Therefore, shutdown cleanup must not discard these Sock structures by
 *      freeing or dropping them directly.  The sockets have to pass through
 *      the normal SockRelease() close path so that the driver's Close
 *      callback is invoked and driver-private state is released.
 *
 *      The optional counterPtr argument points to the current gauge associated
 *      with the list being drained.  When provided, it is decremented for each
 *      socket released.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Closes the socket, releases request/socket resources via SockRelease(),
 *      invokes driver-specific close handling, and updates the optional queue
 *      gauge.
 *
 *----------------------------------------------------------------------
 */
static void
DriverCloseSockList(const char *label, Sock *sockPtr, size_t *counterPtr)
{
    Ns_Log(Debug, "DriverCloseSockList driver shutdown %s sockPtr %p",
           label, (const void *)sockPtr);

    while (sockPtr != NULL) {
        Sock *nextPtr = sockPtr->nextPtr;

        Ns_Log(Debug,
               "... driver shutdown %s sock %d sockPtr %p arg %p flags %.8x",
               label,
               sockPtr->sock,
               (const void *)sockPtr,
               sockPtr->arg,
               sockPtr->flags);

        sockPtr->nextPtr = NULL;

        if (counterPtr != NULL) {
            QueueStatsDecr(*counterPtr, label);
        }

        /*
         * These sockets are still owned by the driver thread at shutdown.
         * They may carry driver-private state in sock->arg.  In particular,
         * nsssl stores an NssslSockCtx there, so the driver's Close callback
         * must be reached before the Sock is discarded.
         */
        SockRelease(sockPtr, SOCK_CLOSE, 0);

        sockPtr = nextPtr;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * DriverAcceptReadySocket --
 *
 *      Accept and process one connection from a listening socket that
 *      was reported ready.  Depending on the result of the initial
 *      socket read, queue the connection for request processing,
 *      spooling, additional reading, or waiting for a connection
 *      thread.
 *
 * Results:
 *      DRIVER_ACCEPT_OUTCOME_ACCEPTED when a connection was accepted
 *      and dispatched successfully.
 *
 *      DRIVER_ACCEPT_OUTCOME_RETRY when accept should be attempted
 *      again, for example after EINTR or a connection-specific reset
 *      or abort.
 *
 *      DRIVER_ACCEPT_OUTCOME_DRAINED when accept returned
 *      EAGAIN/EWOULDBLOCK and the listener should be polled again.
 *
 *      DRIVER_ACCEPT_OUTCOME_STOP for a listener or resource error for
 *      which the current accept sweep should be terminated.
 *
 * Side effects:
 *      May update driver statistics and queues, append a socket to
 *      *readPtrPtr or *waitPtrPtr, queue a request for connection-thread
 *      processing, or pass a socket to the spooler.  May log accept
 *      errors.
 *
 *----------------------------------------------------------------------
 */
static DriverAcceptOutcome
DriverAcceptReadySocket(Driver *drvPtr, NS_SOCKET listenSock,
                  Sock **readPtrPtr, Sock **waitPtrPtr,
                  const Ns_Time *nowPtr)
{
    SockState     state;
    unsigned long errorCode = 0u;
    Sock         *sockPtr = NULL;
    bool          accepted = NS_FALSE;

    state = SockAccept(drvPtr, listenSock, &sockPtr, nowPtr, NULL,
                       &errorCode, &accepted);

    switch (state) {
    case SOCK_SPOOL:
        drvPtr->stats.spooled++;
        SockSpoolerQueue(drvPtr, sockPtr);
        break;

    case SOCK_MORE:
        drvPtr->stats.partial++;
        SockTimeout(sockPtr, nowPtr, &drvPtr->recvwait);
        Push(sockPtr, *readPtrPtr);
        drvPtr->stats.reading++;
        break;

    case SOCK_READY:
        if (SockQueue(sockPtr, nowPtr) == NS_TIMEOUT) {
            Push(sockPtr, *waitPtrPtr);
            drvPtr->stats.waiting++;
        }
        break;

    case SOCK_ERROR: {
        char errorBuffer[256];
        int  sockerrno;

        if (accepted) {
            /*
             * The transport connection was accepted but discarded during
             * immediate read-ahead. SockAccept() has already released it.
             * Continue draining the listener.
             */
            return DRIVER_ACCEPT_OUTCOME_ACCEPTED;
        }

        if (errorCode == 0u) {
            Ns_Log(Warning,
                   "sockAccept on fd %d returned an unspecified error",
                   listenSock);
            return DRIVER_ACCEPT_OUTCOME_STOP;
        }

        if (Ns_ErrorCodeGetErrno(errorCode, &sockerrno)) {
            if (NS_ERRNO_WOULDBLOCK(sockerrno)) {
                return DRIVER_ACCEPT_OUTCOME_DRAINED;
            }
            if (sockerrno == NS_EINTR
                || sockerrno == NS_ECONNRESET
                || sockerrno == NS_ECONNABORTED) {
                return DRIVER_ACCEPT_OUTCOME_RETRY;
            }
        } else {
            /*
             * A non-system TLS error occurred after the TCP connection
             * had been accepted. Discard that connection and continue
             * draining the listener.
             */
            return DRIVER_ACCEPT_OUTCOME_RETRY;
        }

        Ns_Log(Warning, "sockAccept on fd %d returned error: %s",
               listenSock,
               Ns_ErrorString(errorCode, errorBuffer, sizeof(errorBuffer)));

        return DRIVER_ACCEPT_OUTCOME_STOP;
    }
    case SOCK_BADHEADER:      NS_FALL_THROUGH;
    case SOCK_BADREQUEST:     NS_FALL_THROUGH;
    case SOCK_CLOSE:          NS_FALL_THROUGH;
    case SOCK_CLOSETIMEOUT:   NS_FALL_THROUGH;
    case SOCK_ENTITYTOOLARGE: NS_FALL_THROUGH;
    case SOCK_READERROR:      NS_FALL_THROUGH;
    case SOCK_READTIMEOUT:    NS_FALL_THROUGH;
    case SOCK_SHUTERROR:      NS_FALL_THROUGH;
    case SOCK_TOOMANYHEADERS: NS_FALL_THROUGH;
    case SOCK_WRITEERROR:     NS_FALL_THROUGH;
    case SOCK_QUEUEFULL:      NS_FALL_THROUGH;
    case SOCK_WRITETIMEOUT:
        Ns_Fatal("driver: SockAccept returned: %s",
                 SockStateString(state));
    }

    return DRIVER_ACCEPT_OUTCOME_ACCEPTED;
}



/*
 *----------------------------------------------------------------------
 *
 * DriverThread --
 *
 *      Main listening socket driver thread.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Connections are accepted on the configured listen sockets,
 *      placed on the run queue to be serviced, and gracefully
 *      closed when done.  Async sockets have the entire request read
 *      here before queuing as well.
 *
 *----------------------------------------------------------------------
 */
static void
DriverThread(void *arg)
{
    Driver        *drvPtr = (Driver*)arg;
    Ns_Time        now, diff, retryAt = {0, 0};
    char           charBuffer[1], drain[1024];
    int            pollTimeout;
    TCL_SIZE_T     nrBindaddrs = 0;
    bool           stopping, bufferedInput = NS_FALSE;
    unsigned int   flags;
    Sock          *sockPtr, *nextPtr, *closePtr = NULL, *waitPtr = NULL, *readPtr = NULL;
    PollData       pdata;

    Ns_ThreadSetName("-driver:%s-", drvPtr->threadName);
    Ns_Log(Notice, "starting %s", drvPtr->threadName);

    flags = NS_DRIVER_THREAD_STARTED;

    nrBindaddrs = NsDriverBindAddresses(drvPtr);
    if (nrBindaddrs > 0) {
        NsDriverStartSpoolers(drvPtr);
        flags |= NS_DRIVER_THREAD_READY;
    } else {
        Ns_Log(Warning, "could not bind any of the following addresses, stopping this driver: %s",
               drvPtr->address);
        flags |= (NS_DRIVER_THREAD_FAILED | NS_DRIVER_THREAD_SHUTDOWN);
    }

    Ns_MutexLock(&drvPtr->lock);
    drvPtr->flags |= flags;
    Ns_CondBroadcast(&drvPtr->cond);
    Ns_MutexUnlock(&drvPtr->lock);

    /*
     * Loop forever until signaled to shut down and all
     * connections are complete and gracefully closed.
     */

    PollCreate(&pdata);
    Ns_GetTime(&now);
    stopping = ((flags & NS_DRIVER_THREAD_SHUTDOWN) != 0u);

    if (!stopping) {
        Ns_Log(Notice, "driver: accepting connections");
    }

    while (!stopping) {
        int  nrWaiting;
        bool reanimation = NS_FALSE;

        PollReset(&pdata);
        (void)PollSet(&pdata, drvPtr->trigger[0], (short)POLLIN, NULL);

        /*
         * Set the bits for all active drivers having a listening port
         * registered.
         */
        {
            TCL_SIZE_T addr;
            for (addr = 0; addr < nrBindaddrs; addr++) {
                drvPtr->pidx[addr] = PollSet(&pdata, drvPtr->listenfd[addr],
                                          (short)POLLIN, NULL);
            }
        }

        /*
         * If there are any closing or read-ahead sockets, set the bits
         * and determine the minimum relative timeout.
         *
         * TODO: the various poll timeouts should probably be configurable.
         */

        if (readPtr == NULL && closePtr == NULL) {
            pollTimeout = 10 * 1000;

        } else {

            for (sockPtr = readPtr; sockPtr != NULL; sockPtr = sockPtr->nextPtr) {
                SockPoll(sockPtr, (short)POLLIN, &pdata);
            }
            for (sockPtr = closePtr; sockPtr != NULL; sockPtr = sockPtr->nextPtr) {
                SockPoll(sockPtr, (short)POLLIN, &pdata);
            }

            if (pdata.timeout.sec == TIME_T_MAX) {
                /*
                 * No deadline set. Use default instead.
                 */
                pollTimeout = 10 * 1000;

            } else if (Ns_DiffTime(&pdata.timeout, &now, &diff) > 0)  {
                /*
                 * The resolution of "pollTimeout" is ms, therefore, we round
                 * up. If we would round down (e.g. 500 microseconds to 0 ms),
                 * the time comparison later would determine that it is too
                 * early.
                 */
                pollTimeout = (int)Ns_TimeToMilliseconds(&diff) + 1;

                /*
                 * Negative timeouts are potentially harmful (wait forever).
                 */
                assert(pollTimeout >= 0);

            } else {
                pollTimeout = 0;
            }
        }

        if (waitPtr != NULL) {
            int retryMs;

            if (retryAt.sec == 0) {
                retryAt = now;
                Ns_IncrTime(&retryAt, 0, QUEUE_RETRY_MS * 1000);
            }
            if (Ns_DiffTime(&retryAt, &now, &diff) <= 0
                || diff.sec > 0 || diff.usec > QUEUE_RETRY_MS * 1000) {
                /* Deadline reached or clock moved backwards. */
                retryMs = 0;
                retryAt = now;
            } else {
                retryMs = (int)((diff.usec + 999) / 1000);
            }
            if (retryMs < pollTimeout) {
                pollTimeout = retryMs;
            }
        }
        nrWaiting = PollWait(&pdata, bufferedInput ? 0 : pollTimeout);
        bufferedInput = NS_FALSE;
        reanimation = PollIn(&pdata, 0);

        Ns_Log(DriverDebug, "=== PollWait returned %d, trigger[0] %d", nrWaiting, reanimation);

        if (reanimation && unlikely(ns_recv(drvPtr->trigger[0], charBuffer, 1u, 0) != 1)) {
            const char *errstr = ns_sockstrerror(ns_sockerrno);

            Ns_Fatal("driver: trigger ns_recv() failed: %s", errstr);
        }
        /*
         * Perform driver maintenance after an explicit wakeup or a poll
         * timeout. Ensure that the configured minimum number of connection
         * threads is running and, later in this loop, retry sockets retained
         * by the driver after a previous NS_TIMEOUT from NsQueueConn().
         *
         * Retrying on timeout is important when connection capacity was
         * released by work from another driver, since that event does not
         * necessarily trigger this driver explicitly.
         */
        if ((nrWaiting == 0) || reanimation) {
            const NsServer *servPtr = drvPtr->servPtr;

            if (servPtr != NULL) {
                /*
                 * Check if we have to reanimate the current server.
                 */
                NsEnsureRunningConnectionThreads(servPtr, NULL);

            } else {
                /*
                 * Reanimation check on all servers.
                 */
                NsForeachHashValue(&nsconf.servertable, EnsureRunningCB, NULL);
            }
        }

        /*
         * Update the current time and drain and/or release any
         * closing sockets.
         */
        Ns_GetTime(&now);

        if (closePtr != NULL) {
            sockPtr  = closePtr;
            closePtr = NULL;
            while (sockPtr != NULL) {
                nextPtr = sockPtr->nextPtr;
                QueueStatsDecr(drvPtr->stats.closing, "driver closing");

                if (unlikely(PollHup(&pdata, sockPtr->pidx))) {
                    /*
                     * Peer has closed the connection
                     */
                    SockRelease(sockPtr, SOCK_CLOSE, 0);
                } else if (likely(PollIn(&pdata, sockPtr->pidx))) {
                    /*
                     * Got some data
                     */
                    ssize_t received = ns_recv(sockPtr->sock, drain, sizeof(drain), 0);
                    if (received <= 0) {
                        Ns_Log(DriverDebug, "poll closewait pollin; sockrelease SOCK_READERROR (sock %d)",
                               sockPtr->sock);
                        SockRelease(sockPtr, SOCK_READERROR, 0);
                    } else {
                        Push(sockPtr, closePtr);
                        drvPtr->stats.closing++;
                    }
                } else if (Ns_DiffTime(&sockPtr->timeout, &now, &diff) <= 0) {
                    /* no PollHup, no PollIn, maybe timeout */
                    Ns_Log(DriverDebug, "poll closewait timeout; sockrelease SOCK_CLOSETIMEOUT (sock %d)",
                           sockPtr->sock);
                    SockRelease(sockPtr, SOCK_CLOSETIMEOUT, 0);
                } else {
                    /* too early, keep waiting */
                    Push(sockPtr, closePtr);
                    drvPtr->stats.closing++;
                }
                sockPtr = nextPtr;
            }
        }

        /*
         * Attempt read-ahead of any new connections.
         */

        sockPtr = readPtr;
        readPtr = NULL;

        while (likely(sockPtr != NULL)) {
            nextPtr = sockPtr->nextPtr;

            /*
             * The socket was removed from the driver's read/keepalive wait list.
             * If it is pushed back below, stats.reading will be incremented again.
             */
            QueueStatsDecr(drvPtr->stats.reading, "driver reading");

            if (unlikely(PollHup(&pdata, sockPtr->pidx))) {
                /*
                 * Peer has closed the connection
                 */
                Ns_Log(DriverDebug, "Peer has closed %p", (void*)sockPtr);
                SockRelease(sockPtr, SOCK_CLOSE, 0);

            } else if (unlikely(!PollIn(&pdata, sockPtr->pidx))
                       && ((sockPtr->reqPtr == NULL) || (sockPtr->reqPtr->leftover == 0u))) {
                /*
                 * Got no data for this sockPtr.
                 */
                Ns_Log(DriverDebug, "Got no data for this sockPtr %p", (void*)sockPtr);
                if (Ns_DiffTime(&sockPtr->timeout, &now, &diff) <= 0) {
                    SockRelease(sockPtr, SOCK_READTIMEOUT, 0);
                } else {
                    Push(sockPtr, readPtr);
                    drvPtr->stats.reading++;
                }

            } else {
                /*
                 * Got some data for this sockPtr.
                 * If enabled, perform read-ahead now.
                 */
                assert(drvPtr == sockPtr->drvPtr);
                Ns_Log(DriverDebug, "Got some data for this sockPtr %p", (void*)sockPtr);

                if (likely((drvPtr->opts & NS_DRIVER_ASYNC) != 0u)) {
                    SockState s = SockRead(sockPtr, 0, &now);

                    Ns_Log(DriverDebug, "SockRead on %p returned %s", (void*)sockPtr, SockStateString(s));

                    /*
                     * Queue for connection processing if ready.
                     */

                    switch (s) {
                    case SOCK_SPOOL:
                        drvPtr->stats.spooled++;
                        SockSpoolerQueue(drvPtr, sockPtr);
                        break;

                    case SOCK_MORE:
                        drvPtr->stats.partial++;
                        SockTimeout(sockPtr, &now, &drvPtr->recvwait);
                        Push(sockPtr, readPtr);
                        drvPtr->stats.reading++;
                        break;

                    case SOCK_READY:
                        if (SockQueue(sockPtr, &now) == NS_TIMEOUT) {
                            Push(sockPtr, waitPtr);
                            drvPtr->stats.waiting++;
                        }
                        break;

                    case SOCK_READERROR: {
                        int sockerrno = 0;

                        /*
                         * Use the error recorded by the receive operation. Ambient errno
                         * may belong to an earlier accept(), poll(), or other system call.
                         */
                        if (Ns_ErrorCodeGetErrno(sockPtr->recvErrno, &sockerrno)
                            && sockerrno != 0) {
                            drvPtr->stats.errors++;
                            if (!sockPtr->recvErrorReported) {
                                const bool peerAbort =
                                    sockerrno == NS_ECONNRESET
                                    || sockerrno == NS_ECONNABORTED
                                    || sockerrno == EPIPE;

                                /*
                                 * Match NsDriverSend(): peer disconnects are
                                 * routine, no need to warn.
                                 */
                                Ns_Log(peerAbort ? Ns_LogRequestDebug : Warning,
                                       "sockread returned unexpected result %s (err %s); "
                                       "close socket (%d)",
                                       SockStateString(s),
                                       strerror(sockerrno),
                                       sockPtr->sock);
                            }
                        }

                        SockRelease(sockPtr, s, sockerrno);
                        break;
                    }
                        /*
                         * Already handled or normal cases
                         */
                    case SOCK_ENTITYTOOLARGE:  NS_FALL_THROUGH; /* fall through */
                    case SOCK_BADREQUEST:      NS_FALL_THROUGH; /* fall through */
                    case SOCK_BADHEADER:       NS_FALL_THROUGH; /* fall through */
                    case SOCK_TOOMANYHEADERS:  NS_FALL_THROUGH; /* fall through */
                    case SOCK_QUEUEFULL:       NS_FALL_THROUGH; /* fall through */
                    case SOCK_CLOSE:
                        SockRelease(sockPtr, s, errno);
                        break;

                        /*
                         * Exceptions
                         */
                    case SOCK_CLOSETIMEOUT: NS_FALL_THROUGH; /* fall through */
                    case SOCK_ERROR:        NS_FALL_THROUGH; /* fall through */
                    case SOCK_READTIMEOUT:  NS_FALL_THROUGH; /* fall through */
                    case SOCK_SHUTERROR:    NS_FALL_THROUGH; /* fall through */
                    case SOCK_WRITEERROR:   NS_FALL_THROUGH; /* fall through */
                    case SOCK_WRITETIMEOUT:
                        /*
                         * Write warning just for real errors. E.g. some
                         * modern browsers are unhappy about self-signed
                         * certificates... these would pop up here finally (on
                         * every request).
                         */
                        if (errno != 0) {
                            drvPtr->stats.errors++;
                            Ns_Log(Warning,
                                   "sockread returned unexpected result %s (err %s); close socket (%d)",
                                   SockStateString(s),
                                   ((errno != 0) ? strerror(errno) : NS_EMPTY_STRING),
                                   sockPtr->sock);
                        }
                        SockRelease(sockPtr, s, errno);
                        break;
                    }
                } else {
                    /*
                     * Potentially blocking driver, NS_DRIVER_ASYNC is not defined
                     */
                    if (Ns_DiffTime(&sockPtr->timeout, &now, &diff) <= 0) {
                        drvPtr->stats.errors++;
                        Ns_Log(Notice, "read-ahead has some data, no async sock read ===== diff time %ld",
                               Ns_DiffTime(&sockPtr->timeout, &now, &diff));
                        sockPtr->keep = NS_FALSE;
                        SockRelease(sockPtr, SOCK_READTIMEOUT, 0);
                    } else {
                        if (SockQueue(sockPtr, &now) == NS_TIMEOUT) {
                            Push(sockPtr, waitPtr);
                            drvPtr->stats.waiting++;
                        }
                    }
                }
            }

            sockPtr = nextPtr;
        }

        /*
         * Retry ready sockets retained after a previous queueing timeout.
         * An explicit wakeup normally indicates newly available capacity;
         * the poll-timeout case prevents an inactive driver from retaining
         * such sockets indefinitely. Check the deadline even on a busy
         * driver where unrelated I/O can prevent poll from timing out.
         * Reverse the list so that the oldest sockets are retried first.
         */
        if (waitPtr != NULL
            && (reanimation || nrWaiting == 0
                || (retryAt.sec != 0 && Ns_DiffTime(&now, &retryAt, NULL) >= 0))) {
            retryAt.sec = 0;
            sockPtr = NULL;
            while ((nextPtr = waitPtr) != NULL) {
                waitPtr = nextPtr->nextPtr;
                QueueStatsDecr(drvPtr->stats.waiting, "driver waiting");
                Push(nextPtr, sockPtr);
            }

            while (sockPtr != NULL) {
                nextPtr = sockPtr->nextPtr;
                if (SockQueue(sockPtr, &now) == NS_TIMEOUT) {
                    Push(sockPtr, waitPtr);
                    drvPtr->stats.waiting++;
                }
                sockPtr = nextPtr;
            }
        }

        {
            /*
             * If configured, try to accept more than one request, under heavy load
             * this helps to process more requests
             */
            unsigned int accepted = 0u;
            unsigned int attempted = 0u;
            bool         acceptMore = NS_TRUE;

            while (acceptMore
                   && attempted < (unsigned int)drvPtr->acceptsize
                   && Ns_AtomicUint32LoadRelaxed(&drvPtr->queuesize) < (uint32_t)drvPtr->maxqueuesize) {
                bool retryRound = NS_FALSE;
                bool stopAccepting = NS_FALSE;

                for (TCL_SIZE_T i = 0; i < nrBindaddrs; i++) {
                    DriverAcceptOutcome outcome;

                    /*
                     * Keep both limits strict across multiple bind addresses.
                     */
                    if (attempted >= (unsigned int)drvPtr->acceptsize
                        || Ns_AtomicUint32LoadRelaxed(&drvPtr->queuesize) >= (uint32_t)drvPtr->maxqueuesize) {
                        break;
                    }

                    if (!PollIn(&pdata, drvPtr->pidx[i])) {
                        continue;
                    }

                    attempted++;

                    outcome = DriverAcceptReadySocket(drvPtr, pdata.pfds[drvPtr->pidx[i]].fd,
                                                      &readPtr, &waitPtr, &now);
                    switch (outcome) {
                    case DRIVER_ACCEPT_OUTCOME_ACCEPTED:
                        accepted++;
                        retryRound = NS_TRUE;
                        break;

                    case DRIVER_ACCEPT_OUTCOME_RETRY:
                        retryRound = NS_TRUE;
                        break;

                    case DRIVER_ACCEPT_OUTCOME_DRAINED:
                        break;

                    case DRIVER_ACCEPT_OUTCOME_STOP:
                        stopAccepting = NS_TRUE;
                        break;
                    }

                    if (stopAccepting) {
                        break;
                    }

#ifdef __APPLE__
                    /*
                     * On Darwin, perform at most one accept attempt before
                     * polling the listener again.
                     */
                    acceptMore = NS_FALSE;
                    break;
#endif
                }

                if (stopAccepting || !retryRound) {
                    acceptMore = NS_FALSE;
                }
            }

            if (accepted >= (unsigned int)drvPtr->sockacceptlog ) {
                Ns_Log(Notice, "... sockAccept accepted %u connections", accepted);
            }
        }

        /*
         * Check for shut down and get the list of any closing or
         * keep-alive sockets.
         */

        Ns_MutexLock(&drvPtr->lock);
        sockPtr          = drvPtr->closePtr;
        drvPtr->closePtr = NULL;
        flags            = drvPtr->flags;
        Ns_MutexUnlock(&drvPtr->lock);

        stopping = ((flags & NS_DRIVER_THREAD_SHUTDOWN) != 0u);

        /*
         * Update the timeout for each closing socket and add to the
         * close list if some data has been read from the socket
         * (i.e., it is not a closing keep-alive connection).
         */
        while (sockPtr != NULL) {
            nextPtr = sockPtr->nextPtr;
            if (sockPtr->keep) {

                assert(drvPtr == sockPtr->drvPtr);

                Ns_Log(DriverDebug, "setting keepwait " NS_TIME_FMT " for socket %d",
                       (int64_t)drvPtr->keepwait.sec, drvPtr->keepwait.usec,
                       sockPtr->sock);

                /*
                 * The driver owns the socket again.  RequestFree() may
                 * have saved pipelined input in the request buffer.  Do
                 * not wait for another read event to process those bytes.
                 */
                if (sockPtr->reqPtr != NULL && sockPtr->reqPtr->leftover > 0u) {
                    bufferedInput = NS_TRUE;
                }
                SockTimeout(sockPtr, &now, &drvPtr->keepwait);
                Push(sockPtr, readPtr);
                drvPtr->stats.reading++;
            } else {

                /*
                 * Purely packet oriented drivers set on close the fd to
                 * NS_INVALID_SOCKET. Since we cannot "shutdown" an UDP-socket
                 * for writing, we bypass this call.
                 */
                assert(drvPtr == sockPtr->drvPtr);

                if (sockPtr->sock == NS_INVALID_SOCKET) {
                    SockRelease(sockPtr, SOCK_CLOSE, errno);

                    Ns_Log(DriverDebug, "DRIVER SockRelease: errno %d "
                           "drvPtr->closewait " NS_TIME_FMT,
                           errno, (int64_t)drvPtr->closewait.sec, drvPtr->closewait.usec);

                } else if (shutdown(sockPtr->sock, SHUT_WR) != 0) {
                    SockRelease(sockPtr, SOCK_SHUTERROR, errno);

                } else {
                    Ns_Log(DriverDebug, "setting closewait " NS_TIME_FMT " for socket %d",
                           (int64_t)drvPtr->closewait.sec,  drvPtr->closewait.usec, sockPtr->sock);
                    SockTimeout(sockPtr, &now, &drvPtr->closewait);
                    Push(sockPtr, closePtr);
                    drvPtr->stats.closing++;
                }
            }
            sockPtr = nextPtr;
        }

        /*
         * Close the active drivers if shutdown is pending.
         */

        if (stopping) {
            TCL_SIZE_T i;

            for (i = 0; i < nrBindaddrs; i++) {
                ns_sockclose(drvPtr->listenfd[i]);
                drvPtr->listenfd[i] = NS_INVALID_SOCKET;
            }

            DriverCloseSockList("readPtr", readPtr, &drvPtr->stats.reading);
            readPtr = NULL;

            DriverCloseSockList("waitPtr", waitPtr, &drvPtr->stats.waiting);
            waitPtr = NULL;

            DriverCloseSockList("closePtr", closePtr, &drvPtr->stats.closing);
            closePtr = NULL;
        }
    }

    PollFree(&pdata);

    /*fprintf(stderr, "==== driver exit %p closePtr %p waitPtr %p readPtr %p\n",
      (void*)drvPtr, (void*)closePtr, (void*)waitPtr, (void*)readPtr);*/
    for (sockPtr = readPtr; sockPtr != NULL; sockPtr = nextPtr) {
        nextPtr = sockPtr->nextPtr;
        /*fprintf(stderr, "==== driver exit read %p \n", (void*)sockPtr);*/
        ns_free(sockPtr);
    }

    Ns_Log(Notice, "exiting");

    Ns_MutexLock(&drvPtr->lock);
    drvPtr->flags |= NS_DRIVER_THREAD_STOPPED;
    Ns_CondBroadcast(&drvPtr->cond);
    Ns_MutexUnlock(&drvPtr->lock);
}

static void
PollCreate(PollData *pdata)
{
    NS_NONNULL_ASSERT(pdata != NULL);
    memset(pdata, 0, sizeof(PollData));
}

static void
PollFree(PollData *pdata)
{
    NS_NONNULL_ASSERT(pdata != NULL);
    ns_free(pdata->pfds);
    memset(pdata, 0, sizeof(PollData));
}

static void
PollReset(PollData *pdata)
{
    NS_NONNULL_ASSERT(pdata != NULL);
    pdata->nfds = 0u;
    pdata->timeout.sec = TIME_T_MAX;
    pdata->timeout.usec = 0;
}

/*
 *----------------------------------------------------------------------
 *
 * PollSet --
 *
 *      Add a socket to the PollData's pollfd array, growing the array if
 *      necessary, and update the minimum timeout.
 *
 * Returns:
 *      The index (nfds before increment) at which this socket was installed
 *
 * Side Effects:
 *      - May realloc pdata->pfds to grow the pollfd array by 100 entries.
 *      - Increments pdata->nfds.
 *      - Updates pdata->timeout if *timeoutPtr represents a sooner deadline.
 *
 *----------------------------------------------------------------------
 */
static NS_POLL_NFDS_TYPE
PollSet(PollData *pdata, NS_SOCKET sock, short type, const Ns_Time *timeoutPtr)
{
    NS_NONNULL_ASSERT(pdata != NULL);
    /*
     * Grow the pfds array if necessary.
     */

    if (unlikely(pdata->nfds >= pdata->maxfds)) {
        pdata->maxfds += 100u;
        pdata->pfds = ns_realloc(pdata->pfds, pdata->maxfds * sizeof(struct pollfd));
    }

    /*
     * Set the next pollfd struct with this socket.
     */

    pdata->pfds[pdata->nfds].fd = sock;
    pdata->pfds[pdata->nfds].events = type;
    pdata->pfds[pdata->nfds].revents = 0;

    /*
     * Check for new minimum timeout.
     */

    if (timeoutPtr != NULL && Ns_DiffTime(timeoutPtr, &pdata->timeout, NULL) < 0) {
        pdata->timeout = *timeoutPtr;
    }

    return pdata->nfds++;
}

static int
PollWait(const PollData *pdata, int timeout)
{
    int n;

    NS_NONNULL_ASSERT(pdata != NULL);

    do {
        n = ns_poll(pdata->pfds, pdata->nfds, timeout);
    } while (n < 0  && errno == NS_EINTR);

    if (n < 0) {
        Ns_Fatal("PollWait: ns_poll() failed: %s", ns_sockstrerror(ns_sockerrno));
    }
    return n;
}

/*
 *----------------------------------------------------------------------
 *
 * RequestNew
 *
 *      Allocates or reuses a "Request" struct. The struct might be reused
 *      from the pool or freshly allocated. Counterpart of RequestFree().
 *
 * Results:
 *      None
 *
 * Side effects:
 *      None
 *
 *----------------------------------------------------------------------
 */
static Request *
RequestNew(void)
{
    Request *reqPtr;
    bool     reuseRequest = NS_TRUE;

    /*
     * Try to get a request from the pool of allocated Requests.
     */
    Ns_MutexLock(&reqLock);
    reqPtr = firstReqPtr;
    if (likely(reqPtr != NULL)) {
        firstReqPtr = reqPtr->nextPtr;
    } else {
        reuseRequest = NS_FALSE;
    }
    Ns_MutexUnlock(&reqLock);

    if (reuseRequest) {
        Ns_Log(DriverDebug, "RequestNew reuses a Request");
    }

    /*
     * In case we failed, allocate a new Request.
     */
    if (reqPtr == NULL) {
        Ns_Log(DriverDebug, "RequestNew gets a fresh Request");
        reqPtr = ns_calloc(1u, sizeof(Request));
        Tcl_DStringInit(&reqPtr->buffer);
        reqPtr->headers = NsHeaderSetGet(10);
    }

    return reqPtr;
}

Request *
NsSockEnsureRequest(Sock *sockPtr) {
    if (sockPtr->reqPtr == NULL) {
        sockPtr->reqPtr = RequestNew();
    }
    return sockPtr->reqPtr;
}


/*
 *----------------------------------------------------------------------
 *
 * RequestFree --
 *
 *      Free/clean a socket request structure.  This routine is called
 *      at the end of connection processing or on a socket which
 *      times out during async read-ahead. Counterpart of RequestNew().
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static void
RequestFree(Sock *sockPtr, const char *caller)
{
    Request *reqPtr;
    bool     keep;

    NS_NONNULL_ASSERT(sockPtr != NULL);
    /*
     * Cleanup the request info. When (true) pipelining is active, we have to
     * perform leftover management for some requests which might be (partly)
     * already read in.
     */
    reqPtr = sockPtr->reqPtr;
    assert(reqPtr != NULL);

    Ns_Log(DriverDebug, "RequestFree called from %s", caller);

# ifdef NS_REQUESTFREE_MEMORY_TRACE
    if (Ns_LogSeverityEnabled(Ns_LogMemoryDebug)) {
        const Ns_Set *headers = reqPtr->headers;
        const size_t  bufferLength = (size_t)reqPtr->buffer.length;
        const size_t  bufferSpace = (size_t)reqPtr->buffer.spaceAvl;
        const size_t  headerSize = headers != NULL ? Ns_SetSize(headers) : 0u;
        const size_t  headerMaxSize = headers != NULL ? headers->maxSize : 0u;
#  ifdef NS_SET_DSTRING
        const TCL_SIZE_T headerDataLength = headers != NULL ? headers->data.length : 0;
        const TCL_SIZE_T headerDataSpace = headers != NULL ? headers->data.spaceAvl : 0;
#  endif
        if (headerMaxSize > 128u
            || bufferSpace > 64u * 1024u
#  ifdef NS_SET_DSTRING
            || headerDataSpace > (TCL_SIZE_T)(64u * 1024u)
#  endif
            ) {
            Ns_Log(Ns_LogMemoryDebug,
                   "RequestFree from %s: keep %d "
                   "buffer length %" PRIuz " spaceAvl %" PRIuz " "
                   "headers %p size %" PRIuz " maxSize %" PRIuz
#  ifdef NS_SET_DSTRING
                   " data.length %" PRITcl_Size " data.spaceAvl %" PRITcl_Size
#  endif
                   ,
                   caller,
                   sockPtr->keep,
                   bufferLength,
                   bufferSpace,
                   (const void *)headers,
                   headerSize,
                   headerMaxSize
#  ifdef NS_SET_DSTRING
                   ,
                   headerDataLength,
                   headerDataSpace
#  endif
                   );
        }
    }
# endif /* NS_REQUESTFREE_MEMORY_TRACE */

    /*
     * Clear poolPtr assignment, since this is closely related to the request
     * info. Otherwise, it might survive for persistent connections, and can
     * lead to incorrect pool assignments.
     */
    sockPtr->poolPtr = NULL;


    Ns_Log(DriverDebug, "=== RequestFree cleans %p (avail %" PRIuz
           " keep %d length %" PRIuz " contentLength %" PRIuz ")",
           (void *)reqPtr, reqPtr->avail, sockPtr->keep, reqPtr->length, reqPtr->contentLength);

    keep = (sockPtr->keep) && (reqPtr->avail > reqPtr->contentLength);
    if (keep) {
        size_t      leftover = reqPtr->avail - reqPtr->contentLength;
        const char *offset   = reqPtr->buffer.string + ((size_t)reqPtr->buffer.length - leftover);

        Ns_Log(DriverDebug, "setting leftover to %" PRIuz " bytes", leftover);
        /*
         * Here it is safe to move the data in the buffer, although the
         * reqPtr->content might point to it, since we re-init the content. In
         * case the terminating NUL character was written to the end of the
         * previous buffer, we have to restore the first character.
         */
        memmove(reqPtr->buffer.string, offset, leftover);
        if (reqPtr->savedChar != '\0') {
            reqPtr->buffer.string[0] = reqPtr->savedChar;
        }
        Tcl_DStringSetLength(&reqPtr->buffer, (TCL_SIZE_T)leftover);
        LogBuffer(DriverDebug, "KEEP BUFFER", reqPtr->buffer.string, leftover);
        reqPtr->leftover = leftover;
    } else {
        /*
         * Clean large buffers in order to avoid memory growth on huge
         * uploads (when maxupload is huge)
         */
        /*fprintf(stderr, "=== reuse buffer size %d avail %d dynamic %d\n",
                reqPtr->buffer.length, reqPtr->buffer.spaceAvl,
                reqPtr->buffer.string == reqPtr->buffer.staticSpace);*/
        if (Tcl_DStringLength(&reqPtr->buffer) > 65536) {
            Tcl_DStringFree(&reqPtr->buffer);
        } else {
            /*
             * Reuse buffer, but set length to 0.
             */
            Tcl_DStringSetLength(&reqPtr->buffer, 0);
        }
        reqPtr->leftover = 0u;
    }

    reqPtr->next           = NULL;
    reqPtr->content        = NULL;
    reqPtr->length         = 0u;
    reqPtr->contentLength  = 0u;

    reqPtr->expectedLength = 0u;
    reqPtr->chunkStartOff  = 0u;
    reqPtr->chunkWriteOff  = 0u;

    reqPtr->roff           = 0u;
    reqPtr->woff           = 0u;
    reqPtr->coff           = 0u;
    reqPtr->avail          = 0u;
    reqPtr->savedChar      = '\0';
    reqPtr->parseError     = NULL;
    reqPtr->overlongLineLength = 0u;
    reqPtr->preHttp10      = NS_FALSE;

    /*
     * In the normal request path, headers are usually cleared earlier.
     * For early driver-level terminations, such as queue-full 503 responses
     * or other pre-connection errors, the parsed request headers may still be
     * present here. RequestFree() is the final owner-side cleanup point, so
     * always truncate them before recycling the request object.
     */
    /*assert(reqPtr->headers->size == 0);*/
    if (reqPtr->headers->size > 0) {
#ifdef NS_SET_DSTRING
        Ns_Log(DriverDebug, "RequestFree must trunc reqPtr->headers %p->%p: size %lu/%lu "
               "buffer %" PRITcl_Size "/%" PRITcl_Size,
               (void*)reqPtr, (void*)reqPtr->headers,
               reqPtr->headers->size, reqPtr->headers->maxSize,
               reqPtr->headers->data.length, reqPtr->headers->data.spaceAvl);
#endif
        Ns_SetTrunc(reqPtr->headers, 0u);
    };

    if (reqPtr->auth != NULL) {
        Ns_SetFree(reqPtr->auth);
        reqPtr->auth = NULL;
    }

    if (reqPtr->request.line != NULL) {
        Ns_Log(DriverDebug, "RequestFree calls Ns_ResetRequest on %p", (void*)&reqPtr->request);
        Ns_ResetRequest(&reqPtr->request);
    } else {
        Ns_Log(DriverDebug, "RequestFree does not call Ns_ResetRequest on %p", (void*)&reqPtr->request);
    }

    if (!keep) {
        /*
         * Push the reqPtr to the pool for reuse in other connections.
         */
        sockPtr->reqPtr = NULL;

        Ns_MutexLock(&reqLock);
        reqPtr->nextPtr = firstReqPtr;
        firstReqPtr = reqPtr;
        Ns_MutexUnlock(&reqLock);
        Ns_Log(DriverDebug, "=== Push request structure %p in (to pool)",
               (void*)reqPtr);

    } else {
        /*
         * Keep the partly cleaned up reqPtr associated with the connection.
         */
        Ns_Log(DriverDebug, "=== KEEP request structure %p in sockPtr (don't push into the pool)",
               (void*)reqPtr);
    }
}


/*
 *----------------------------------------------------------------------
 *
 * SockQueueTry --
 *
 *      Select the virtual server and connection pool for a request, when
 *      not already selected, and attempt to queue the socket for handling
 *      by a connection thread.
 *
 *      On the first attempt, SockSetServer() resolves the request host and
 *      virtual server. NsQueueConn() then selects and records the target
 *      connection pool, including the default pool. A later attempt after
 *      NS_TIMEOUT reuses the recorded pool and does not repeat virtual
 *      server or host resolution.
 *
 *      The failure reason is initialized to SOCK_READY. It remains
 *      SOCK_READY when ownership is transferred successfully or retained
 *      by the originating driver after NS_TIMEOUT. SOCK_QUEUEFULL denotes
 *      a terminal queue-overrun rejection, while SOCK_BADHEADER denotes
 *      failure during server or host selection.
 *
 * Results:
 *      NS_OK when ownership was transferred to a connection queue.
 *      NS_TIMEOUT when the originating driver retains ownership for a
 *      later retry. NS_ERROR when server selection or terminal queue
 *      admission fails.
 *
 * Side effects:
 *      May assign the socket's virtual server and connection pool, update
 *      connection-pool accounting, create or wake connection threads, and
 *      transfer ownership of the socket to a connection queue.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
SockQueueTry(Sock *sockPtr, const Ns_Time *timePtr,
             SockState *failurePtr)
{
    Ns_ReturnCode result;

    NS_NONNULL_ASSERT(sockPtr != NULL);
    NS_NONNULL_ASSERT(failurePtr != NULL);
    assert(sockPtr->reqPtr != NULL);

    /*
     * SOCK_READY means that no cleanup is required: ownership was either
     * transferred successfully or retained by the driver for a timed retry.
     */
    *failurePtr = SOCK_READY;

    if (sockPtr->poolPtr == NULL) {
        result = SockSetServer(sockPtr);
    } else {
        /*
         * A previous queue attempt selected the server and connection
         * pool but returned NS_TIMEOUT. Reuse that selection.
         */
        Ns_Log(DriverDebug, "SockQueueTry; sockPtr has already a pool assigned");
        result = NS_OK;
    }

    if (likely(result == NS_OK)) {
        assert(sockPtr->servPtr != NULL
               || *sockPtr->reqPtr->request.method == 'B');

        /*
         * NS_OK transfers ownership to a connection queue. NS_TIMEOUT
         * retains driver ownership for a later retry. NS_ERROR requires
         * caller-side rejection and cleanup.
         */
        result = NsQueueConn(sockPtr, timePtr);
        if (unlikely(result == NS_ERROR)) {
            *failurePtr = SOCK_QUEUEFULL;

#ifdef NS_TRACE_QUEUEFULL_MEMORY
            if (Ns_LogSeverityEnabled(Ns_LogMemoryDebug)) {
                static NS_THREAD_LOCAL size_t queueFullCount = 0u;

                if ((++queueFullCount % 1000u) == 0u) {
                    NsLogMemoryStats("driver queuefull", sockPtr->poolPtr,
                                     Ns_ThreadId(), NULL);
                }
            }
#endif
        }
    } else {
        *failurePtr = SOCK_BADHEADER;
    }

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * SockQueue --
 *
 *      Queue a driver-owned socket using the traditional driver cleanup
 *      policy.
 *
 *      SockQueueTry() performs the queueing attempt. Successful queueing
 *      transfers ownership to a connection queue. A temporary timeout
 *      leaves the socket owned by the driver for a later retry. A
 *      terminal failure releases the socket using the failure state
 *      reported by SockQueueTry().
 *
 *      Drivers requiring transport-specific failure handling, such as
 *      HTTP/3 streams sharing a connection-level transport, should call
 *      SockQueueTry() directly.
 *
 * Arguments:
 *      sockPtr - Socket containing the request to be queued.
 *      timePtr - Current time used by the connection-queue logic, or
 *                NULL to have the queueing code obtain the time.
 *
 * Results:
 *      NS_OK      - Request ownership was transferred to a connection
 *                   queue.
 *      NS_TIMEOUT - The driver retains the socket for a later retry.
 *      NS_ERROR   - Queueing failed and the socket was released.
 *
 * Side effects:
 *      May transfer request ownership to a connection queue. On a
 *      terminal queueing failure, closes and recycles the socket through
 *      SockRelease().
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
SockQueue(Sock *sockPtr, const Ns_Time *timePtr)
{
    SockState     failure;
    Ns_ReturnCode result;

    result = SockQueueTry(sockPtr, timePtr, &failure);

    /*
     * Traditional driver callers transfer no provisional delivery
     * reference. Preserve the existing behavior by releasing requests
     * which failed server mapping or queueing. NS_TIMEOUT leaves failure
     * as SOCK_READY and the socket remains owned by the driver.
     */
    if (failure != SOCK_READY) {
        SockRelease(sockPtr, failure, 0);
    }

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * SockDeliveryAcquire --
 *
 *      Acquire a delivery reference for a socket.
 *
 *      A delivery reference indicates that the connection delivery
 *      machinery may still access the socket and invoke its driver
 *      operations. This includes processing by a connection thread and,
 *      when output is queued asynchronously, by a writer thread.
 *
 *      The reference must be acquired before the socket becomes visible to
 *      another delivery thread.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Increments the socket's delivery-reference count.
 *
 *----------------------------------------------------------------------
 */
static void
SockDeliveryAcquire(Sock *sock)
{
    Sock *sockPtr = (Sock *)sock;

    assert((sockPtr->drvPtr->opts & NS_DRIVER_QUIC) != 0u);

    NsWriterLock();
    sockPtr->flags |= NS_CONN_DELIVERY_TRACKED;
    sockPtr->deliveryRefs++;
    NsWriterUnlock();
}

/*
 *----------------------------------------------------------------------
 *
 * SockDeliveryRelease --
 *
 *      Release a delivery reference previously acquired for a socket.
 *
 *      The reference must not be released until the current delivery owner
 *      can no longer access the socket or invoke its driver operations. When
 *      delivery is transferred from a connection thread to a writer thread,
 *      the writer is responsible for releasing the transferred reference
 *      after asynchronous delivery has finished.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Decrements the socket's delivery-reference count.
 *
 *----------------------------------------------------------------------
 */
static void
SockDeliveryRelease(Sock *sockPtr)
{
    NS_NONNULL_ASSERT(sockPtr != NULL);

    NsWriterLock();
    assert(sockPtr->deliveryRefs > 0u);
    sockPtr->deliveryRefs--;
    if (sockPtr->deliveryRefs == 0u) {
        sockPtr->flags &= ~NS_CONN_DELIVERY_TRACKED;
    }
    NsWriterUnlock();
}

/*
 *----------------------------------------------------------------------
 *
 * NsSockDeliveryRefs --
 *
 *      Return the number of outstanding delivery references for a socket.
 *
 *      A non-zero value means that a connection or writer thread may still
 *      access the socket and invoke its driver operations. Driver-specific
 *      cleanup code can use this value to defer destruction until delivery
 *      has completed.
 *
 * Results:
 *      The current delivery-reference count.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
unsigned int
NsSockDeliveryRefs(const Ns_Sock *sock)
{
    const Sock *sockPtr = (const Sock *)sock;
    unsigned int result;

    NS_NONNULL_ASSERT(sock != NULL);

    NsWriterLock();
    result = sockPtr->deliveryRefs;
    NsWriterUnlock();

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * NsDispatchRequest --
 *
 *      Perform final validation and dispatch of an accepted request
 *      from a driver to the appropriate connection pool.
 *
 *      The function validates singleton HTTP header fields, extracts
 *      selected header values for quick access, and then calls SockQueue()
 *      to determine the virtual server and queue the request for processing.
 *
 *      Before calling SockQueue(), a delivery reference is acquired for the
 *      socket, since a successful queue operation may make the request
 *      immediately visible to a connection thread. The connection thread, or
 *      an optional writer thread, may subsequently invoke driver operations
 *      on the socket.
 *
 *      When SockQueue() does not transfer ownership, the delivery reference
 *      is released before returning.
 *
 * Results:
 *      NS_OK      - Ownership of the socket request was transferred to a
 *                   connection pool.
 *
 *      NS_TIMEOUT - The socket request remains owned by the driver and
 *                   queueing should be retried later.
 *
 *      NS_ERROR   - Validation, server mapping, or queueing failed.
 *                   Ownership remains with the calling driver, which must
 *                   perform final socket cleanup.
 *
 * Side effects:
 *      On NS_OK, leaves one delivery reference associated with the socket.
 *      On NS_TIMEOUT or NS_ERROR, no delivery reference acquired here
 *      remains.
 *
 *----------------------------------------------------------------------
 */
Ns_ReturnCode
NsDispatchRequest(Sock *sockPtr)
{
    Ns_ReturnCode result;
    SockState     failure;

    if (CheckSingletonHeaderFields(sockPtr) != NS_OK) {
        Ns_Log(Error,
               "Invalid host header fields (fields are not singletons)");

        /*
         * Ownership remains with the originating driver.
         */
        return NS_ERROR;
    }

    DeterminePeerAddrFromHeaders(sockPtr);

    /*
     * Protect the socket before queueing can make it visible to a
     * connection thread.
     */
    SockDeliveryAcquire(sockPtr);

    result = SockQueueTry(sockPtr, NULL, &failure);

    if (result != NS_OK) {
        /*
         * Queue ownership was not transferred. Drop only the provisional
         * delivery reference. The originating driver still owns the socket
         * and performs final cleanup.
         */
        SockDeliveryRelease(sockPtr);

        if (result == NS_ERROR && failure == SOCK_QUEUEFULL) {
            SockError(sockPtr, failure, 0);
        }

        if (failure != SOCK_READY) {
            Ns_Log(DriverDebug,
                   "NsDispatchRequest: queueing failed, reason %s",
                   SockStateString(failure));
        }
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * SockPoll --
 *
 *      Arrange for given Sock to be monitored.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Sock fd will be monitored for readability on next spin of
 *      DriverThread.
 *
 *----------------------------------------------------------------------
 */
static void
SockPoll(Sock *sockPtr, short type, PollData *pdata)
{
    NS_NONNULL_ASSERT(sockPtr != NULL);
    NS_NONNULL_ASSERT(pdata != NULL);

    sockPtr->pidx = PollSet(pdata, sockPtr->sock, type, &sockPtr->timeout);
}

/*
 *----------------------------------------------------------------------
 *
 * SockTimeout --
 *
 *      Update socket with timeout
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Socket timeout will have nowPtr + timeout value
 *
 *----------------------------------------------------------------------
 */
static void
SockTimeout(Sock *sockPtr, const Ns_Time *nowPtr, const Ns_Time *timeout)
{
    NS_NONNULL_ASSERT(sockPtr != NULL);
    sockPtr->timeout = *nowPtr;
    Ns_IncrTime(&sockPtr->timeout, timeout->sec, timeout->usec);
}

/*
 *----------------------------------------------------------------------
 *
 * SockRecyclePush --
 *
 *      Return a socket to the driver's recycle list.
 *
 *      In assertion-enabled builds, verify that a QUIC socket has no
 *      outstanding delivery references. Such references allow connection
 *      or writer threads to access the socket and therefore must be
 *      released before the structure can be recycled.
 *
 *      Under the driver lock, verify that the socket is not already on
 *      the recycle list, mark it as recycled, and insert it at the head
 *      of the list.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Updates the socket flags and linkage and modifies the driver's
 *      recycle list. Assertion-enabled builds additionally inspect the
 *      delivery-reference count of QUIC sockets.
 *
 *----------------------------------------------------------------------
 */
static inline void
SockRecyclePush(Driver *drvPtr, Sock *sockPtr)
{
#ifndef NDEBUG
    if ((drvPtr->opts & NS_DRIVER_QUIC) != 0u) {
        const unsigned int deliveryRefs =
            NsSockDeliveryRefs((Ns_Sock *)sockPtr);

        assert(deliveryRefs == 0u);
    }
#endif

    Ns_MutexLock(&drvPtr->lock);

    assert((sockPtr->flags & NS_CONN_SOCK_RECYCLED) == 0u);

    sockPtr->flags |= NS_CONN_SOCK_RECYCLED;
    sockPtr->nextPtr = drvPtr->sockPtr;
    drvPtr->sockPtr = sockPtr;

    Ns_MutexUnlock(&drvPtr->lock);
}

/*
 *----------------------------------------------------------------------
 *
 * SockRecyclePop --
 *
 *      Remove and return the first socket from the driver's recycle list.
 *
 * Results:
 *      The recycled socket, or NULL when the list is empty.
 *
 * Side effects:
 *      Removes the socket from the recycle list, clears its recycled marker
 *      and list linkage.
 *
 *----------------------------------------------------------------------
 */
static inline Sock *
SockRecyclePop(Driver *drvPtr)
{
    Sock *sockPtr;

    Ns_MutexLock(&drvPtr->lock);

    sockPtr = drvPtr->sockPtr;
    if (likely(sockPtr != NULL)) {
        if (unlikely((sockPtr->flags & NS_CONN_SOCK_RECYCLED) == 0u)) {
            Ns_Log(Error,
                   "SockRecyclePop: corrupt recycle head %p flags %.8x next %p "
                   "deliveryRefs %u queuesize %u",
                   (void *)sockPtr,
                   sockPtr->flags,
                   (void *)sockPtr->nextPtr,
                   NsSockDeliveryRefs((Ns_Sock *)sockPtr),
                   (unsigned int)Ns_AtomicUint32LoadRelaxed(&drvPtr->queuesize));
        }
        assert((sockPtr->flags & NS_CONN_SOCK_RECYCLED) != 0u);

        drvPtr->sockPtr = sockPtr->nextPtr;

        sockPtr->nextPtr = NULL;
        sockPtr->flags &= ~NS_CONN_SOCK_RECYCLED;
    }

    Ns_MutexUnlock(&drvPtr->lock);

    return sockPtr;
}


/*
 *----------------------------------------------------------------------
 *
 * SockAccept --
 *
 *      Accept and initialize a new Sock in sockPtrPtr.
 *
 * Results:
 *      SOCK_READY, SOCK_MORE, SOCK_SPOOL,
 *      SOCK_ERROR + NULL sockPtr.
 *
 * Side effects:
 *      Read-ahead may be attempted on new socket.
 *
 *----------------------------------------------------------------------
 */
static SockState
SockAccept(Driver *drvPtr, NS_SOCKET sock, Sock **sockPtrPtr, const Ns_Time *nowPtr,
           void *arg, unsigned long *errorCodePtr, bool *acceptedPtr)
{
    Sock                   *sockPtr;
    SockState               sockStatus;
    NS_DRIVER_ACCEPT_STATUS status;
    int                     acceptErrno;

    NS_NONNULL_ASSERT(drvPtr != NULL);

    if (errorCodePtr != NULL) {
        *errorCodePtr = 0u;
    }
    if (acceptedPtr != NULL) {
        *acceptedPtr = NS_FALSE;
    }

    sockPtr = SockNew(drvPtr);
    /*
     * Pass the arg to the Accept function in sockPtr->arg.
     */
    sockPtr->arg = arg;

    /*
     * Accept the new connection.
     */
    Ns_SetSockErrno(0);
    status = DriverAccept(sockPtr, sock);
    acceptErrno = ns_sockerrno;

    /*if (unlikely(status == NS_DRIVER_ACCEPT_ERROR)
        && sockPtr->recvErrno == 0u
        && acceptErrno == 0) {
        Ns_Log(Warning,
               "DEBUG DriverAccept returned an error without an error code: "
               "driver %s, socket %d",
               drvPtr->threadName, sockPtr->sock);
        }*/

    if (unlikely(status == NS_DRIVER_ACCEPT_ERROR)) {
        sockStatus = SOCK_ERROR;

        if (errorCodePtr != NULL) {
            *errorCodePtr = sockPtr->recvErrno;

            if (*errorCodePtr == 0u && acceptErrno != 0) {
                *errorCodePtr = (unsigned long)acceptErrno;
            }
        }
        /*
         * We reach this point frequently, especially on Linux, when attempting
         * to accept multiple connections in one sweep. Usually errno is EAGAIN.
         */
        SockRecyclePush(drvPtr, sockPtr);
        sockPtr = NULL;

    } else {
        /*
         * The driver accepted the transport connection. Subsequent failure
         * during immediate read-ahead must not be classified as an accept()
         * failure.
         */
        if (acceptedPtr != NULL) {
            *acceptedPtr = NS_TRUE;
        }

        sockPtr->acceptTime = *nowPtr;
        (void)Ns_AtomicUint32FetchAddRelaxed(&drvPtr->queuesize, 1u);

        if (status == NS_DRIVER_ACCEPT_DATA) {

            /*
             * If there is already data present then read it without
             * polling if we're in async mode.
             */

            if ((drvPtr->opts & NS_DRIVER_ASYNC) != 0u) {
                sockStatus = SockRead(sockPtr, 0, nowPtr);

                if ((int)sockStatus < 0) {
                    int sockerrno = 0;

                    Ns_Log(DriverDebug, "SockRead returned status %s",
                           SockStateString(sockStatus));

                    if (errorCodePtr != NULL) {
                        *errorCodePtr = sockPtr->recvErrno;
                    }

                    (void)Ns_ErrorCodeGetErrno(sockPtr->recvErrno, &sockerrno);
                    SockRelease(sockPtr, sockStatus, sockerrno);

                    sockStatus = SOCK_ERROR;
                    sockPtr = NULL;
                }

            } else {
                /*
                 * Queue this socket without reading, NsGetRequest() in the
                 * connection thread will perform actual reading of the
                 * request.
                 */
                sockStatus = SOCK_READY;
            }

        } else if (status == NS_DRIVER_ACCEPT_QUEUE) {
            /*
             *  We need to call NsSockEnsureRequest() to make sure socket has
             *  request structure allocated.
             */
            NsSockEnsureRequest(sockPtr);
            sockStatus = SOCK_READY;
        } else {
            sockStatus = SOCK_MORE;
        }
    }

    *sockPtrPtr = sockPtr;

    return sockStatus;
}


int
NsSockAccept(Ns_Driver *drvPtr, NS_SOCKET sock, Ns_Sock **sockPtrPtr, const Ns_Time *nowPtr, void *arg)
{
    return SockAccept((Driver *)drvPtr, sock, (Sock**)sockPtrPtr, nowPtr, arg, NULL, NULL);
}


/*
 *----------------------------------------------------------------------
 *
 * SockNew --
 *
 *      Allocate and/or initialize a Sock structure. Counterpart of
 *      SockRelease().
 *
 * Results:
 *      SockPtr
 *
 * Side effects:
 *      Potentially new memory is allocated.
 *
 *----------------------------------------------------------------------
 */
static Sock *
SockNew(Driver *drvPtr)
{
    Sock *sockPtr;

    NS_NONNULL_ASSERT(drvPtr != NULL);

    sockPtr = SockRecyclePop(drvPtr);

    if (sockPtr == NULL) {
        size_t sockSize = sizeof(Sock) + (nsconf.nextSlsId * sizeof(Ns_Callback *));
        sockPtr = ns_calloc(1u, sockSize);
        /*fprintf(stderr, "=== SockNew %p\n", (void*)sockPtr);*/
        sockPtr->drvPtr = drvPtr;
    } else {
        sockPtr->tfd     = 0;
        sockPtr->taddr   = NULL;
        sockPtr->flags   = 0u;
        sockPtr->arg     = NULL;
        sockPtr->poolPtr = NULL;
        sockPtr->recvSockState = NS_SOCK_NONE;
        sockPtr->recvErrno = 0u;
        sockPtr->sendErrno = 0u;
    }
    return sockPtr;
}

/*
 *----------------------------------------------------------------------
 *
 * SockReleaseEx --
 *
 *      Release a driver socket after request processing has completed.
 *
 *      The function records the final socket state, closes the underlying
 *      socket unless it is to be kept, releases socket-local storage,
 *      updates the driver's queue accounting, frees any associated request,
 *      and returns the Sock structure to the driver's free list for reuse.
 *
 *      The keep argument controls whether SockClose() keeps the underlying
 *      socket descriptor open. This is required by transports such as QUIC,
 *      where multiple logical streams may share the same UDP socket.
 *
 *      QUIC sockets are not released while a delivery reference remains
 *      outstanding. In that case, the function logs the attempted
 *      premature release and returns without modifying the socket.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      For a releasable socket, may close the socket descriptor, invoke
 *      registered cleanup callbacks, free the associated request,
 *      decrement the driver queue size, and place the Sock structure on
 *      the reusable-socket list. A QUIC socket with outstanding delivery
 *      references is left unchanged and an error is logged.
 *
 *----------------------------------------------------------------------
 */
static void
SockReleaseEx(Sock *sockPtr, SockState reason, int err, bool keep)
{
    Driver *drvPtr;

    NS_NONNULL_ASSERT(sockPtr != NULL);

    drvPtr = sockPtr->drvPtr;
    assert(drvPtr != NULL);

    if ((drvPtr->opts & NS_DRIVER_QUIC) != 0u) {
        const unsigned int deliveryRefs =
            NsSockDeliveryRefs((Ns_Sock *)sockPtr);

        if (deliveryRefs > 0u) {
            Ns_Log(Error,
                   "attempt to release delivery-owned socket %p refs %u "
                   "reason %s keep %d",
                   (void *)sockPtr,
                   deliveryRefs,
                   SockStateString(reason),
                   keep);
            return;
        }
    }

    Ns_Log(DriverDebug,
           "SockRelease reason %s err %d keep %d (sock %d)",
           SockStateString(reason), err, keep, sockPtr->sock);

    if (reason == SOCK_ERROR) {
        /*
         * In case of early errors, try to provide a more specific
         * error code rather than just 400.
         */
        Ns_Log(DriverDebug, "... flags %.6x", sockPtr->flags);
        if ((sockPtr->flags & NS_CONN_ENTITYTOOLARGE) != 0) {
            reason = SOCK_ENTITYTOOLARGE;
        }
    }

    SockError(sockPtr, reason, err);

    if (sockPtr->sock != NS_INVALID_SOCKET) {
        SockClose(sockPtr, (int)keep);
    } else {
        Ns_Log(DriverDebug,
               "SockRelease bypasses SockClose, since we have an invalid socket");
    }

    NsSlsCleanup(sockPtr);

    if (unlikely(!Ns_AtomicUint32DecrIfPositiveRelaxed(&drvPtr->queuesize))) {
        Ns_Log(Warning, "SockReleaseEx: driver %s queue size is already zero", drvPtr->threadName);
    }

    if (sockPtr->reqPtr != NULL) {
        RequestFree(sockPtr, "SockRelease");
    }

    SockRecyclePush(drvPtr, sockPtr);
}

/*
 *----------------------------------------------------------------------
 *
 * SockRelease --
 *
 *      Release a driver socket using the normal close semantics.
 *
 *      This is the internal convenience wrapper for SockReleaseEx().
 *      It closes the underlying socket descriptor, performs all associated
 *      cleanup, and returns the Sock structure to the driver's free list.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      See SockReleaseEx().
 *
 *----------------------------------------------------------------------
 */
static void
SockRelease(Sock *sockPtr, SockState reason, int err)
{
    SockReleaseEx(sockPtr, reason, err, NS_FALSE);
}

/*
 *----------------------------------------------------------------------
 *
 * NsSockRelease --
 *
 *      Release a socket obtained through NsSockAccept() and return its
 *      internal Sock structure to the owning driver's free list.
 *
 *      This function provides the module-facing counterpart to
 *      NsSockAccept(). It performs the complete driver-socket cleanup,
 *      including request and socket-local-storage cleanup and queue
 *      accounting.
 *
 *      When keep is true, the underlying socket descriptor is preserved.
 *      This is useful for logical connections or streams which do not own
 *      the transport socket, such as HTTP/3 streams sharing a QUIC UDP
 *      socket.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Releases resources associated with the socket and recycles the
 *      internal Sock structure. The underlying descriptor may be closed
 *      when keep is false.
 *
 *----------------------------------------------------------------------
 */
void
NsSockRelease(Ns_Sock *sockPtr, bool keep)
{
    NS_NONNULL_ASSERT(sockPtr != NULL);

    SockReleaseEx((Sock *)sockPtr, SOCK_CLOSE, 0, keep);
}


/*
 *----------------------------------------------------------------------
 *
 * SockError --
 *
 *      Log error message for given socket
 *      reuse.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static void
SockError(Sock *sockPtr, SockState reason, int err)
{
    const char *errMsg = NULL;

    NS_NONNULL_ASSERT(sockPtr != NULL);

    switch (reason) {
    case SOCK_READY: NS_FALL_THROUGH; /* fall through */
    case SOCK_SPOOL: NS_FALL_THROUGH; /* fall through */
    case SOCK_MORE:  NS_FALL_THROUGH; /* fall through */
    case SOCK_CLOSE: NS_FALL_THROUGH; /* fall through */
    case SOCK_CLOSETIMEOUT:
        /* This is normal, never log. */
        break;

    case SOCK_READTIMEOUT:
        /*
         * For this case, whether this is acceptable or not
         * depends upon whether this sock was a keep-alive
         * that we were allowing to 'linger'.
         */
        if (!sockPtr->keep) {
            errMsg = "Timeout during read";
        }
        break;

    case SOCK_WRITETIMEOUT:
        errMsg = "Timeout during write";
        break;

    case SOCK_READERROR:
        errMsg = "Unable to read request";
        break;

    case SOCK_WRITEERROR:
        errMsg = "Unable to write request";
        break;

    case SOCK_SHUTERROR:
        errMsg = "Unable to shutdown socket";
        break;

    case SOCK_BADREQUEST:
        errMsg = "Bad Request";
        SockSendResponse(sockPtr, reason, 400, errMsg, NULL);
        break;

    case SOCK_TOOMANYHEADERS:
        errMsg = "Too Many Request Headers";
        SockSendResponse(sockPtr, reason, 414, errMsg, NULL);
        break;

    case SOCK_BADHEADER:
        errMsg = "Invalid Request Header";
        SockSendResponse(sockPtr, reason, 400, errMsg, NULL);
        break;

    case SOCK_ENTITYTOOLARGE:
        errMsg = "Request Entity Too Large";
        SockSendResponse(sockPtr, reason, 413, errMsg, NULL);
        break;

    case SOCK_ERROR:
        errMsg = "Unknown Error";
        SockSendResponse(sockPtr, reason, 400, errMsg, NULL);
        break;

    case SOCK_QUEUEFULL:
        errMsg = "Service Unavailable";
        Ns_Log(DriverDebug, "rejectoverrun");
        if (sockPtr->poolPtr != NULL && sockPtr->poolPtr->wqueue.retryafter.sec > 0) {
            Ns_Set *headers = Ns_SetCreate(NULL);
            char    value[TCL_INTEGER_SPACE];

            (void)ns_uint64toa(value, (uint64_t)sockPtr->poolPtr->wqueue.retryafter.sec);
            Ns_SetPut(headers, "retry-after", value);

            SockSendResponse(sockPtr, reason, 503, errMsg, headers);
            Ns_SetFree(headers);
        } else {
            SockSendResponse(sockPtr, reason, 503, errMsg, NULL);
        }
        break;
    }

    if (errMsg != NULL) {
        char ipString[NS_IPADDR_SIZE];

        Ns_Log(DriverDebug, "SockError: %s (%d: %s), sock: %d, peer: [%s]:%d, request: %.99s",
               errMsg,
               err, (err != 0) ? strerror(err) : NS_EMPTY_STRING,
               sockPtr->sock,
               ns_inet_ntop((struct sockaddr *)&(sockPtr->sa), ipString, sizeof(ipString)),
               Ns_SockaddrGetPort((struct sockaddr *)&(sockPtr->sa)),
               (sockPtr->reqPtr != NULL) ? sockPtr->reqPtr->buffer.string : NS_EMPTY_STRING);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * AddNslogEntry --
 *
 *      Add an entry to the access log, when the request is not handled by the
 *      trace of a connection thread.
 *
 *      Applications:
 *       - direct replies from the driver thread (via SockSendResponse())
 *       - 100 CONTINUE,
 *       - cases where the TRACE is not called in the connection thread.
 *
 * Results:
 *      A diagnostic if request data needed for logging is missing.
 *
 * Side effects:
 *      Potentially adding an entry to the access.log file.
 *
 *----------------------------------------------------------------------
 */
static const char *
AddNslogEntry(Sock *sockPtr, int statusCode, Ns_Conn *connPtr)
{
    bool isConnConstructed;
    Conn conn;

    NS_NONNULL_ASSERT(sockPtr != NULL);

    if (connPtr == NULL) {
        /*
         * We want to call LogTrace(), but we have no connPtr structure. The
         * connection structure contains the relevant information for the
         * access.log entry. If possible, construct a connPtr on the fly based
         * on the information provided by sockPtr.
         */
        if (sockPtr->reqPtr != NULL && sockPtr->reqPtr->headers != NULL) {
            const char *auth;
            const NsServer *servPtr;
            /*
             * It is possible to create a connection structure on the
             * fly.
             */
            isConnConstructed = NS_TRUE;
            connPtr = (Ns_Conn *)&conn;

            memset(&conn, 0, sizeof(conn));

            conn.drvPtr             = sockPtr->drvPtr;
            conn.reqPtr             = sockPtr->reqPtr;
            conn.request            = sockPtr->reqPtr->request;
            conn.headers            = conn.reqPtr->headers;
            conn.responseStatus     = statusCode;
            conn.acceptTime         = sockPtr->acceptTime;
            conn.requestQueueTime   = sockPtr->acceptTime;
            conn.requestDequeueTime = sockPtr->acceptTime;
            conn.filterDoneTime     = sockPtr->acceptTime;

            /*
             * We need the server to determine the poolPtr. When not already
             * set in the sockPtr, we have to get it via driver and defMapPtr,
             * since for global drivers, drvPtr->servPtr == NULL.
             */
            servPtr = sockPtr->servPtr;
            if (servPtr == NULL && sockPtr->drvPtr->defMapPtr != NULL) {
                servPtr = sockPtr->drvPtr->defMapPtr->servPtr;
            }
            if (sockPtr->poolPtr != NULL) {
                conn.poolPtr = sockPtr->poolPtr;
            } else if (servPtr != NULL) {
                conn.poolPtr = servPtr->pools.defaultPtr;
            } else {
                /*
                 * No server owns this request. There is no access log to
                 * write to, but the driver can still send the response.
                 */
                return NULL;
            }

            Ns_ConnSetPeer((Ns_Conn*)&conn,
                           (struct sockaddr *)&(sockPtr->sa),
                           (struct sockaddr *)&(sockPtr->clientsa)
                           );
            /*
             * If the request managed to be parsed successfully by
             * Ns_ParseHeader(), the request headers are set up. This is not
             * the case when, e.g., the request line is already invalid.
             * Even, when Ns_ParseHeader() fails during request parsing, we
             * have a valid but empty Ns_Set for the headers.
             *
             * We could parse the provided header string into the output
             * headers in the future.
             */

            Ns_Log(Debug, "AddNslogEntry headers: # %ld output headers %p",
                   conn.headers->size, (void*)conn.outputheaders);
            //Ns_SetPrint(NULL, conn.headers);

            //auth = Ns_SetIGet(conn.headers, "authorization");
            auth = sockPtr->extractedHeaderFields[NS_EXTRACTED_HEADER_AUTHORIZATION];
            if (auth != NULL) {
                NsParseAuth(&conn, auth);
            }
        } else {
            /*
             * We want to construct a connection structure, but we
             * cannot fill it with the necessary information.  This
             * means, that the function is called in a situation,
             * where the initialization of the connection was not
             * finished. In this case connPtr is still NULL;
             */
            return sockPtr->reqPtr == NULL
                ? "cannot add access-log entry: request missing"
                : "cannot add access-log entry: request headers missing";
        }
    } else {
        /*
         * connPtr was provided.
         */
        assert(connPtr != NULL);
        isConnConstructed = NS_FALSE;
    }
    if (connPtr != NULL) {
        ConnPool   *poolPtr = ((Conn*)connPtr)->poolPtr;
        const char *authUser = Ns_ConnAuthUser(connPtr);

        Ns_Log(Debug, "--- non-trace access log entry: constructed %d user '%s' \"%s\" %d %ld",
               isConnConstructed,
               authUser != NULL ? authUser : "-",
               connPtr->request.line,
               Ns_ConnResponseStatus(connPtr),
               Ns_ConnContentSent(connPtr));
        /*
         * Finally call the trace proc LogTrace() with the provided or
         * constructed connection.
         */
        if (poolPtr != NULL) {
            Tcl_DString ds;
            const char *poolName;

            assert(poolPtr->pool != NULL);
            poolName = *poolPtr->pool == '\0' ? "default" : poolPtr->pool;

            Tcl_DStringInit(&ds);
            Tcl_DStringAppend(&ds,  Ns_ThreadGetName(), TCL_INDEX_NONE);
            Ns_ThreadSetName("%s%s-", ds.string, poolName);
            NsRunSelectedTraces(connPtr, "nslog:conntrace");
            Ns_ThreadSetName("%s", ds.string);
            Tcl_DStringFree(&ds);
        } else {
            NsRunSelectedTraces(connPtr, "nslog:conntrace");
        }
    }
    return NULL;
}

void
NsAddNslogEntry(Sock *sockPtr, int statusCode, Ns_Conn *connPtr, const char *UNUSED(headers))
{
    const char *diagnostic = AddNslogEntry(sockPtr, statusCode, connPtr);

    if (diagnostic != NULL) {
        Ns_Log(Warning, "non-trace access log entry for status %d: %s", statusCode, diagnostic);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * HdrSanitizeValue --
 *
 *      Append a response header value to the supplied Tcl_DString while
 *      converting every embedded newline into a folded continuation line.
 *      A tab is inserted after each newline so that subsequent text cannot
 *      be interpreted as a separate response header field.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Appends the transformed value to out. Existing contents of out are
 *      preserved.
 *
 *----------------------------------------------------------------------
 */
static void
HdrSanitizeValue(const char *value, Tcl_DString *out)
{
    const char *p = value, *lb;
    while ((lb = strchr(p, '\n')) != NULL) {
        Tcl_DStringAppend(out, p, (TCL_SIZE_T)(lb - p));
        Tcl_DStringAppend(out, "\n\t", 2);
        p = lb + 1;
    }
    Tcl_DStringAppend(out, p, TCL_INDEX_NONE);
}

/*
 *----------------------------------------------------------------------
 *
 * h1_headersEncodeProc --
 *
 *      Encode an HTTP/1 response status line and header fields into the
 *      Tcl_DString supplied as out_obj. httpVersion determines the
 *      response protocol version and statusCode determines the status
 *      line. The supplied header set is expected to contain the merged,
 *      sanitized response headers.
 *
 *      This is the default response-header encoder when a driver does
 *      not provide a protocol-specific Ns_HeadersEncodeProc.
 *
 * Results:
 *      NS_TRUE when the headers were encoded successfully; otherwise
 *      NS_FALSE.
 *
 * Side effects:
 *      Appends the encoded status line, header fields, and terminating
 *      empty line to out_obj. When out_len is non-NULL, stores the
 *      resulting number of encoded bytes there.
 *
 *----------------------------------------------------------------------
 */
static bool
h1_headersEncodeProc(Ns_Sock *sock,
                     double httpVersion,
                     int statusCode,
                     const Ns_Set *merged,
                     void *out_obj,
                     size_t *out_len)   /* optional: set to ds.length */
{
    Tcl_DString    *dsPtr = (Tcl_DString *)out_obj;
    const Sock     *sockPtr = (const Sock *)sock;
    const NsServer *servPtr = sockPtr->servPtr;

    if (dsPtr == NULL) {
        if (out_len != NULL) {
            *out_len = 0u;
        }
        return NS_FALSE;
    }

    assert(merged != NULL);

    /* Status line */
    Ns_DStringPrintf(dsPtr, "HTTP/%.1f %d %s\r\n",
                     httpVersion,
                     statusCode,
                     NsHttpStatusPhrase(statusCode));

    if (servPtr != NULL && servPtr->opts.h3enabled) {
        const Driver *drvPtr = (const Driver*)(sock->driver);

        Ns_DStringPrintf(dsPtr, "alt-svc: h3=\":%hu\"; ma=86400; persist=1\r\n", drvPtr->port);
        Ns_Log(Debug, "quic: added <Alt-Svc: h3=\":%hu\"; ma=86400; persist=1>", drvPtr->port);
    }

    for (size_t i = 0u; i < Ns_SetSize(merged); ++i) {
        const char *key   = Ns_SetKey(merged, i);
        const char *value = Ns_SetValue(merged, i);
        if (key != NULL && value != NULL) {
            const char *lineBreak = strchr(value, INTCHAR('\n'));

            if (lineBreak == NULL) {
                Ns_DStringVarAppend(dsPtr, key, ": ", value, "\r\n", NS_SENTINEL);
            } else {
                Tcl_DString sanitize;
                /*
                 * We have to sanititize the header field to avoid
                 * an HTTP response splitting attack. After each
                 * newline in the value, we insert a TAB character
                 * (see Section 4.2 in RFC 2616)
                 */
                Tcl_DStringInit(&sanitize);
                HdrSanitizeValue(value, &sanitize);
                Ns_DStringVarAppend(dsPtr, key, ": ",
                                    Tcl_DStringValue(&sanitize), "\r\n", NS_SENTINEL);
                Tcl_DStringFree(&sanitize);
            }
        }
    }

    Ns_Log(Ns_LogRequestDebug, "response headers:\n%s", dsPtr->string);
    Tcl_DStringAppend(dsPtr, "\r\n", 2);
    return NS_TRUE;
}

/*
 *----------------------------------------------------------------------
 *
 * NsDriverAppendRequestLimitDiagnostic --
 *
 *      Append diagnostics for the request limits exceeded by this request.
 *      The flags may already have been transferred to the connection.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Appends to the supplied Tcl_DString.
 *
 *----------------------------------------------------------------------
 */
void
NsDriverAppendRequestLimitDiagnostic(Tcl_DString *dsPtr, const Sock *sockPtr,
                                     unsigned int flags)
{
    const Request *reqPtr = sockPtr->reqPtr;

    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(sockPtr != NULL);
    assert(reqPtr != NULL);

    if ((flags & NS_CONN_ENTITYTOOLARGE) != 0u) {
        Ns_DStringPrintf(dsPtr, "request too large, length=%" PRIuz ", maxinput=%" TCL_LL_MODIFIER "d",
                         reqPtr->contentLength, sockPtr->drvPtr->maxinput);
    }
    if (reqPtr->overlongLineLength != 0u) {
        Ns_DStringPrintf(dsPtr, "%srequest%s line is too long (%" PRIuz " bytes)",
                         dsPtr->length != 0 ? "; " : "",
                         (flags & NS_CONN_LINETOOLONG) != 0u ? " header" : "",
                         reqPtr->overlongLineLength);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * SockSendResponse --
 *
 *      Send an HTTP response directly to the client using the
 *      driver callback.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      May not sent the complete response to the client
 *      if encountering non-writable connection socket.
 *
 *----------------------------------------------------------------------
 */
static void
SockSendResponse(Sock *sockPtr, SockState reason, int statusCode,
                 const char *errMsg, const Ns_Set *extraHeaders)
{
    Tcl_DString  ds;
    Ns_Set      *responseHeaders;
    const char  *accessDiagnostic;
    bool         encoded;
    ssize_t      sent = 0, tosend = 0;

    NS_NONNULL_ASSERT(sockPtr != NULL);
    NS_NONNULL_ASSERT(errMsg != NULL);

    responseHeaders = Ns_SetCreate(NULL);
    Ns_SetPut(responseHeaders, "content-type", "text/plain; charset=utf-8");

    if (extraHeaders != NULL) {
        Ns_SetIMerge(responseHeaders, extraHeaders);
    }

    Ns_Log(Debug,
           "SockSendResponse finishes request with status code %d "
           "msg <%s>",
           statusCode, errMsg);

    accessDiagnostic = AddNslogEntry(sockPtr, statusCode, NULL);

    Tcl_DStringInit(&ds);
    encoded = NsDriverEncodeResponseHeaders(sockPtr, 1.0, statusCode,
                                            responseHeaders, &ds, NULL);
    if (encoded) {
        struct iovec iov;

        /*
         * For HTTP/1, ds contains the serialized headers. For HTTP/3,
         * the encoder stores the header block in StreamCtx and ds is empty.
         * The zero-length send still marks the H3 headers as ready.
         */
        ns_iov_set(&iov, ds.string, (size_t)ds.length);
        tosend = (ssize_t)iov.iov_len;

        sent = NsDriverSend(sockPtr, &iov, 1, 0u);
    }
    Ns_SetFree(responseHeaders);

    /*
     * Keep secondary failures on the rejection entry where possible.
     * Reuse the response buffer now that the send attempt is complete.
     */
    Tcl_DStringSetLength(&ds, 0);
    if (!encoded) {
        Tcl_DStringAppend(&ds, "; could not encode response headers", TCL_INDEX_NONE);
    } else if (sent < tosend) {
        Ns_DStringPrintf(&ds, "; partial write while sending response (%" PRIdz " < %" PRIdz ")",
                         sent, tosend);
    }
    if (accessDiagnostic != NULL) {
        Ns_DStringVarAppend(&ds, "; ", accessDiagnostic, NS_SENTINEL);
    }

    /*
     * In case we have a request structure, complain in the system log about
     * the bad request.
     */
    if (sockPtr->reqPtr != NULL) {
        Request     *reqPtr = sockPtr->reqPtr;
        const char  *requestLine = (reqPtr->request.line != NULL)
            ? reqPtr->request.line
            : NS_EMPTY_STRING;
        const char  *legacy = reqPtr->preHttp10 ? " [pre-HTTP/1.0]" : "";

        /*
         * Check, if bad request looks like a TLS handshake. If yes, there is
         * no need to print out the received buffer.
         */
        if (unlikely(statusCode == 400
                     || (statusCode < 500
                         && (reqPtr->overlongLineLength != 0u
                             || (sockPtr->flags & NS_CONN_ENTITYTOOLARGE) != 0u)))) {
            char peer[NS_IPADDR_SIZE];
            const char *bufferString = reqPtr->buffer.string;

            (void)ns_inet_ntop((struct sockaddr *)&(sockPtr->sa), peer, NS_IPADDR_SIZE);

            if (statusCode == 400
                && reqPtr->buffer.length >= 3
                && bufferString[0] == (char)0x16 && bufferString[1] >= 3
                && bufferString[2] == 1) {
                char hostname[254];
                bool haveSni = ClientHelloSni((const unsigned char *)bufferString,
                                              (size_t)reqPtr->buffer.length, hostname);

                Ns_Log(Warning, "invalid request %d (%s) from peer %s: received TLS handshake "
                       "on a non-TLS connection%s%s%s",
                       statusCode, errMsg, peer,
                       haveSni ? "; SNI hostname " : "",
                       haveSni ? hostname : "", ds.string);

            } else {
                Tcl_DString dsReqLine, dsBuffer, limits;
                const size_t excerptLimit = 256u;
                const size_t requestLength = strlen(requestLine);
                const size_t bufferLength = (size_t)reqPtr->buffer.length;

                /*
                 * These are errors, which might need some investigation based
                 * on details of the received buffer. Keep the diagnostics in
                 * one entry so each rejection is one logged issue.
                 */
                Tcl_DStringInit(&limits);
                NsDriverAppendRequestLimitDiagnostic(&limits, sockPtr, sockPtr->flags);
                Tcl_DStringInit(&dsReqLine);
                Tcl_DStringInit(&dsBuffer);
                Ns_Log(Warning, "invalid request: %d (%s) from peer %s%s%s%s%s request '%s%s'%s"
                       " offsets: read %" PRIuz
                       " write %" PRIuz " content %" PRIuz " avail %" PRIuz
                       "; REQ BUFFER: %s%s%s",
                       statusCode, errMsg,
                       peer,
                       reqPtr->parseError != NULL ? ": " : "",
                       reqPtr->parseError != NULL ? reqPtr->parseError : "",
                       limits.length != 0 ? ": " : "", limits.string,
                       Ns_DStringAppendPrintable(&dsReqLine, NS_FALSE, NS_FALSE, requestLine,
                                                 MIN(requestLength, excerptLimit)),
                       requestLength > excerptLimit ? "..." : "", legacy,
                       reqPtr->roff,
                       reqPtr->woff,
                       reqPtr->coff,
                       reqPtr->avail,
                       Ns_DStringAppendPrintable(&dsBuffer, NS_FALSE, NS_FALSE,
                                                 bufferString, MIN(bufferLength, excerptLimit)),
                       bufferLength > excerptLimit ? "..." : "", ds.string);
                Tcl_DStringFree(&limits);
                Tcl_DStringFree(&dsReqLine);
                Tcl_DStringFree(&dsBuffer);
            }
        } else if (statusCode >= 500
                   && !(reason == SOCK_QUEUEFULL
                        && sockPtr->poolPtr != NULL
                        && sockPtr->poolPtr->wqueue.rejectoverrun)) {
            /*
             * An explicitly configured queue-overrun rejection is expected
             * admission control. The 503 response, access entry and dropped
             * counter are preserved; do not warn for every rejected request.
             * Keep warnings for other failures and unconfigured overruns.
             */
            const char *poolName = (sockPtr->poolPtr != NULL)
                ? sockPtr->poolPtr->pool
                : NULL;

            if (reason == SOCK_QUEUEFULL) {
                if (poolName != NULL && *poolName != '\0') {
                    Ns_Log(Warning,
                           "request returns %d (%s) in connection pool '%s': queue full; see access log for request%s%s",
                           statusCode, errMsg, poolName, legacy, ds.string);
                } else {
                    Ns_Log(Warning,
                           "request returns %d (%s): queue full; see access log for request%s%s",
                           statusCode, errMsg, legacy, ds.string);
                }
            } else {
                if (poolName != NULL && *poolName != '\0') {
                    Ns_Log(Warning,
                           "request returns %d (%s) in connection pool '%s': %s%s",
                           statusCode, errMsg, poolName, requestLine, ds.string);
                } else {
                    Ns_Log(Warning,
                           "request returns %d (%s): %s%s",
                           statusCode, errMsg, requestLine, ds.string);
                }
            }
        } else if (ds.length != 0) {
            char peer[NS_IPADDR_SIZE];

            (void)ns_inet_ntop((struct sockaddr *)&sockPtr->sa, peer, sizeof(peer));
            Ns_Log(Warning, "request returns %d (%s) from peer %s%s",
                   statusCode, errMsg, peer, ds.string);
        }
    } else {
        Ns_Log(Warning, "invalid request: %d (%s) - no request information available%s",
               statusCode, errMsg, ds.string);
    }
    Tcl_DStringFree(&ds);
}

/*
 *----------------------------------------------------------------------
 *
 * SockTrigger --
 *
 *      Wakeup DriversThread from blocking ns_poll().
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      DriversThread will wake up.
 *
 *----------------------------------------------------------------------
 */
static void
SockTrigger(NS_SOCKET sock)
{
    /*
     * In case the trigger was not properly set up, ignore the triggering
     * attempt. This might happen in some error conditions or during startup
     * and shutdown.
     */
    if ((sock != 0) && send(sock, NS_EMPTY_STRING, 1, 0) != 1) {
        const char *errstr = ns_sockstrerror(ns_sockerrno);

        Ns_Log(Error, "driver: trigger send() failed: %s", errstr);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * SockClose --
 *
 *      Closes connection socket, does all cleanups. The input parameter
 *      "keep" might be NS_TRUE/NS_FALSE or -1 if undecided.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      None
 *
 *----------------------------------------------------------------------
 */
static void
SockClose(Sock *sockPtr, int keep)
{
    bool finalKeep = NS_FALSE, isQuic;

    NS_NONNULL_ASSERT(sockPtr != NULL);

    isQuic = (sockPtr->drvPtr->opts & NS_DRIVER_QUIC) != 0u;

    if (keep != 0) {
        finalKeep = DriverKeep(sockPtr);
    }

    if (isQuic && unlikely(finalKeep)) {
        Ns_Log(Error,
               "driver %s: QUIC keepProc returned true; ignoring result",
               sockPtr->drvPtr->threadName);
        finalKeep = NS_FALSE;
    }

    if (!finalKeep) {
        DriverClose(sockPtr);
    }

    if (isQuic) {
        sockPtr->keep = NS_FALSE;
    } else {
        Ns_MutexLock(&sockPtr->drvPtr->lock);
        sockPtr->keep = finalKeep;
        Ns_MutexUnlock(&sockPtr->drvPtr->lock);
    }

    /*
     * Unconditionally remove temporary file, connection thread
     * should take care about very large uploads.
     */

    if (sockPtr->tfile != NULL) {
        unlink(sockPtr->tfile);
        ns_free(sockPtr->tfile);
        sockPtr->tfile = NULL;

        if (sockPtr->tfd > 0) {
            /*
             * Close and reset fd. The fd should be > 0 unless we are in error
             * conditions.
             */
            (void) ns_close(sockPtr->tfd);
        }
        sockPtr->tfd = 0;

    } else if (sockPtr->tfd > 0) {
        /*
         * This must be a fd allocated via Ns_GetTemp();
         */
        Ns_ReleaseTemp(sockPtr->tfd);
        sockPtr->tfd = 0;
    }

#ifndef _WIN32
    /*
     * Un-map temp file used for spooled content.
     */
    if (sockPtr->taddr != NULL) {
        munmap(sockPtr->taddr, (size_t)sockPtr->tsize);
        sockPtr->taddr = NULL;
    }
#endif
}


/*
 *----------------------------------------------------------------------
 *
 * ChunkedDecode --
 *
 *      Reads the content from the incoming request buffer and tries
 *      to decode chunked encoding parts. The function can be called
 *      repeatedly and with incomplete input and overwrites the buffer
 *      with the decoded data optionally. The decoded data is always
 *      shorter than the encoded one.
 *
 * Results:
 *      SOCK_READY when chunk was complete, SOCK_MORE when more data is
 *      required, or some error condition.
 *
 * Side effects:
 *      Updates the buffer if update is true (and adjusts
 *      reqPtr->chunkWriteOff).  Updates always reqPtr->chunkStartOff to allow
 *      incremental operations.
 *
 *----------------------------------------------------------------------
 */
static SockState
ChunkedDecode(Request *reqPtr, bool update)
{
    const Tcl_DString *bufPtr;
    const char        *end;
    char              *chunkStart;
    SockState          result = SOCK_MORE;

    NS_NONNULL_ASSERT(reqPtr != NULL);

    bufPtr = &reqPtr->buffer;
    end = bufPtr->string + bufPtr->length;
    chunkStart = bufPtr->string + reqPtr->chunkStartOff;

    while (reqPtr->chunkStartOff < (size_t)bufPtr->length) {
        char *p = strstr(chunkStart, "\r\n"), *numberEnd;
        long  chunkLength;
        char *dataStart, *dataEnd, *nextChunk;

        if (p == NULL) {
            Ns_Log(DriverDebug, "ChunkedDecode: chunk did not find end-of-line");
            result = SOCK_MORE;
            break;
        }

        *p = '\0';
        errno = 0;
        chunkLength = strtol(chunkStart, &numberEnd, 16);
        Ns_Log(DriverDebug, "ChunkedDecode: chunkLength %ld, <%s>", chunkLength, chunkStart);

        if (errno == ERANGE) {
            reqPtr->parseError = "ChunkedDecode: chunk length overflow";
            *p = '\r';
            result = SOCK_BADREQUEST;
            break;
        }

        if (chunkLength < 0) {
            reqPtr->parseError = "ChunkedDecode: negative chunk length";
            *p = '\r';
            result = SOCK_BADREQUEST;
            break;
        }

        if (chunkStart == numberEnd) {
            reqPtr->parseError = "ChunkedDecode: invalid chunk length";
            *p = '\r';
            result = SOCK_BADREQUEST;
            break;
        }

        /*
         * Allow chunk extensions, but reject other junk after the size.
         * This must be checked while p is still temporarily NUL.
         */
        while (CHARTYPE(space, *numberEnd) != 0) {
            numberEnd++;
        }
        if (*numberEnd != '\0' && *numberEnd != ';') {
            reqPtr->parseError = "ChunkedDecode: invalid chunk length suffix";
            *p = '\r';
            result = SOCK_BADREQUEST;
            break;
        }
        *p = '\r';

        dataStart = p + 2;

        /*
         * Nonzero chunk: require the announced data bytes. Do not form
         * dataStart + chunkLength until we know it stays inside the received
         * buffer.
         */
        if ((uint64_t)chunkLength > (uint64_t)(end - dataStart)) {
            Ns_Log(DriverDebug, "ChunkedDecode: chunk data incomplete");
            result = SOCK_MORE;
            break;
        }
        dataEnd = dataStart + chunkLength;

        /*
         * The terminating zero-size chunk is complete only once the
         * trailer section has been terminated by an empty line.
         */
        if (chunkLength == 0) {
            const char *trailerStart = dataStart;
            const char *trailerEnd;

            if (trailerStart + 2 <= end
                && trailerStart[0] == '\r'
                && trailerStart[1] == '\n') {

                reqPtr->chunkStartOff = (size_t)((trailerStart + 2) - bufPtr->string);
                result = SOCK_READY;
                break;
            }

            trailerEnd = strstr(trailerStart, "\r\n\r\n");
            if (trailerEnd == NULL) {
                Ns_Log(DriverDebug, "ChunkedDecode: incomplete trailer section");
                result = SOCK_MORE;
                break;
            }

            reqPtr->chunkStartOff = (size_t)((trailerEnd + 4) - bufPtr->string);
            result = SOCK_READY;
            break;
        }

        /*
         * Nonzero chunk: require the announced data bytes. Normally, require
         * the trailing CRLF as well. Compatibility exception: when
         * X-Expected-Entity-Length is present, some WebDAV clients stop exactly
         * after the final announced data bytes, without the trailing chunk CRLF
         * and without the terminating zero-size chunk.
         */
        if ((end - dataEnd) < 2) {
            size_t currentContentLength =
                (reqPtr->chunkWriteOff - reqPtr->coff) + (size_t)chunkLength;

            if (reqPtr->expectedLength != 0u
                && currentContentLength >= reqPtr->expectedLength
                && dataEnd == end) {

                if (update) {
                    char *writeBuffer = bufPtr->string + reqPtr->chunkWriteOff;

                    memmove(writeBuffer, dataStart, (size_t)chunkLength);
                    reqPtr->chunkWriteOff += (size_t)chunkLength;
                    *(writeBuffer + chunkLength) = '\0';
                }

                /*
                 * Do not return SOCK_READY here. This is still not a standard
                 * complete chunked message. Let SockParse() apply the explicit
                 * X-Expected-Entity-Length compatibility rule.
                 */
                reqPtr->chunkStartOff = (size_t)(dataEnd - bufPtr->string);
                result = SOCK_MORE;
                break;
            }

            Ns_Log(DriverDebug, "ChunkedDecode: trailing CRLF after chunk data incomplete");
            result = SOCK_MORE;
            break;
        }

        if (dataEnd[0] != '\r' || dataEnd[1] != '\n') {
            reqPtr->parseError = "ChunkedDecode: missing CRLF after chunk data";
            result = SOCK_BADREQUEST;
            break;
        }

        if (update) {
            char *writeBuffer = bufPtr->string + reqPtr->chunkWriteOff;

            memmove(writeBuffer, dataStart, (size_t)chunkLength);
            reqPtr->chunkWriteOff += (size_t)chunkLength;
            *(writeBuffer + chunkLength) = '\0';
        }

        nextChunk = dataEnd + 2;
        reqPtr->chunkStartOff = (size_t)(nextChunk - bufPtr->string);
        chunkStart = nextChunk;

        /*
         * A nonzero chunk is not the end of the chunked message.
         */
        result = SOCK_MORE;
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * SockRead --
 *
 *      Read content from the given Sock, processing the input as
 *      necessary.  This is the core callback routine designed to
 *      either be called repeatedly within the DriverThread during
 *      an async read-ahead or in a blocking loop in NsGetRequest()
 *      at the start of connection processing.
 *
 * Results:
 *      SOCK_READY: Request is ready for processing.
 *      SOCK_MORE:  More input is required.
 *      SOCK_ERROR: Client drop or timeout.
 *      SOCK_SPOOL: Pass input handling to spooler
 *      SOCK_CLOSE: peer closed connection
 *      SOCK_BADREQUEST
 *      SOCK_BADHEADER
 *      SOCK_TOOMANYHEADERS
 *
 * Side effects:
 *      The Request structure will be built up for use by the
 *      connection thread.  Also, before returning SOCK_READY,
 *      the next byte to read mark and bytes available are set
 *      to the beginning of the content, just beyond the headers.
 *
 *      Contents may be spooled into temp file and mmap-ed
 *
 *----------------------------------------------------------------------
 */
static SockState
SockRead(Sock *sockPtr, int spooler, const Ns_Time *timePtr)
{
    const Driver       *drvPtr;
    Request      *reqPtr;
    Tcl_DString  *bufPtr;
    struct iovec  buf;
    char          tbuf[16384];
    size_t        buflen, nread;
    ssize_t       n;
    SockState     resultState;

    NS_NONNULL_ASSERT(sockPtr != NULL);
    drvPtr = sockPtr->drvPtr;

    tbuf[0] = '\0';

    /*
     * In case of "keepwait", the accept time is not meaningful and
     * reset to 0. In such cases, update "acceptTime" to the actual
     * begin of a request. This part is intended for async drivers.
     */
    if (sockPtr->acceptTime.sec == 0) {
        assert(timePtr != NULL);
        sockPtr->acceptTime = *timePtr;
    }

    /*
     * Initialize request structure if needed.
     */
    NsSockEnsureRequest(sockPtr);

    /*
     * On the first read, attempt to read-ahead "bufsize" bytes.
     * Otherwise, read only the number of bytes left in the
     * content.
     */

    reqPtr = sockPtr->reqPtr;
    bufPtr = &reqPtr->buffer;
    if (reqPtr->length == 0u) {
        nread = drvPtr->bufsize;
    } else {
        nread = reqPtr->length - reqPtr->avail;
    }

    /*
     * Grow the buffer to include space for the next bytes.
     */

    buflen = (size_t)bufPtr->length;
    n = (ssize_t)(buflen + nread);
    if (unlikely(n > drvPtr->maxinput)) {
        n = (ssize_t)drvPtr->maxinput;
        nread = (size_t)n - buflen;
        if (nread == 0u) {
            Ns_Log(DriverDebug, "SockRead: maxinput reached %" TCL_LL_MODIFIER "d",
                   drvPtr->maxinput);
            return SOCK_ERROR;
        }
    }

    /*
     * Use temp file for content larger than "readahead" bytes.
     */
#ifndef _WIN32
    if (reqPtr->coff > 0u                     /* We are in the content part (after the header) */
        && !reqPtr->chunkStartOff             /* Never spool chunked encoded data since we decode in memory */
        && reqPtr->length > (size_t)drvPtr->readahead /* We need more data */
        && sockPtr->tfd <= 0                  /* We have no spool fd */
        ) {
        const DrvSpooler *spPtr = &drvPtr->spooler;

        Ns_Log(DriverDebug, "SockRead: require temporary file for content spooling (length %" PRIuz" > readahead "
               "%" TCL_LL_MODIFIER "d)",
               reqPtr->length, drvPtr->readahead);

        /*
         * In driver mode send this Sock to the spooler thread if
         * it is running
         */

        if (spooler == 0 && spPtr->threads > 0) {
            return SOCK_SPOOL;
        }

        /*
         * If "maxupload" is specified and content size exceeds the configured
         * values, spool uploads into normal temp file (not deleted).  We do
         * not want to map such large files into memory.
         */
        if (drvPtr->maxupload > 0
            && reqPtr->length > (size_t)drvPtr->maxupload
            ) {
            size_t tfileLength = strlen(drvPtr->uploadpath) + 16u;

            sockPtr->tfile = ns_malloc(tfileLength);
            snprintf(sockPtr->tfile, tfileLength, "%s/%d.XXXXXX", drvPtr->uploadpath, sockPtr->sock);
            sockPtr->tfd = ns_mkstemp(sockPtr->tfile);
            if (sockPtr->tfd == NS_INVALID_FD) {
                Ns_Log(Error, "SockRead: cannot create spool file with template '%s': %s",
                       sockPtr->tfile, strerror(errno));
            }
        } else {
            /*
             * Get a temporary fd. These FDs are used for mmapping.
             */

            sockPtr->tfd = Ns_GetTemp();
        }

        if (unlikely(sockPtr->tfd == NS_INVALID_FD)) {
            Ns_Log(DriverDebug, "SockRead: spool fd invalid");
            return SOCK_ERROR;
        }

        n = (ssize_t)((size_t)bufPtr->length - reqPtr->coff);
        assert(n >= 0);
        if (ns_write(sockPtr->tfd, bufPtr->string + reqPtr->coff, (size_t)n) != n) {
            return SOCK_WRITEERROR;
        }
        Tcl_DStringSetLength(bufPtr, 0);
    }
#endif
    if (sockPtr->tfd > 0) {
        buf.iov_base = tbuf;
        buf.iov_len = MIN(nread, sizeof(tbuf));
    } else {
        Tcl_DStringSetLength(bufPtr, (TCL_SIZE_T)(buflen + nread));
        buf.iov_base = bufPtr->string + reqPtr->woff;
        buf.iov_len = nread;
    }

    if (reqPtr->leftover > 0u) {
        /*
         * There is some leftover in the buffer, don't read but take the
         * leftover instead as input.
         */
        n = (ssize_t)reqPtr->leftover;
        reqPtr->leftover = 0u;
        buflen = 0u;
        Ns_Log(DriverDebug, "SockRead receive from leftover %" PRIdz " bytes", n);
    } else {
        /*
         * Receive actually some data from the driver.
         */
        n = NsDriverRecv(sockPtr, &buf, 1, NULL);
        Ns_Log(DriverDebug, "SockRead receive from network %" PRIdz " bytes sockState %.2x",
               n, (int)sockPtr->recvSockState);
    }

    {
        Ns_SockState nsSockState = sockPtr->recvSockState;
        /*
         * The nsSockState has one of the following values, when provided:
         *
         *      NS_SOCK_READ, NS_SOCK_DONE, NS_SOCK_AGAIN, NS_SOCK_EXCEPTION,
         *      NS_SOCK_TIMEOUT
         */
        switch (nsSockState) {
        case NS_SOCK_TIMEOUT:  NS_FALL_THROUGH; /* fall through */
        case NS_SOCK_EXCEPTION:
            return SOCK_READERROR;
        case NS_SOCK_AGAIN:
            Tcl_DStringSetLength(bufPtr, (TCL_SIZE_T)buflen);
            return SOCK_MORE;
        case NS_SOCK_DONE:
            return SOCK_CLOSE;
        case NS_SOCK_READ:
            break;

        case NS_SOCK_CANCEL:  NS_FALL_THROUGH; /* fall through */
        case NS_SOCK_EXIT:    NS_FALL_THROUGH; /* fall through */
        case NS_SOCK_INIT:    NS_FALL_THROUGH; /* fall through */
        case NS_SOCK_WRITE:
            Ns_Log(Warning, "SockRead received unexpected state %.2x from driver", nsSockState);
            return SOCK_READERROR;

        case NS_SOCK_NONE:
            /*
             * Old style state management based on "n" and "errno", which is
             * more fragile. We keep there for old-style drivers.
             */
            if (n < 0) {
                Tcl_DStringSetLength(bufPtr, (TCL_SIZE_T)buflen);
                /*
                 * The driver returns -1 when the peer closed the connection, but
                 * clears the errno such we can distinguish from error conditions.
                 */
                if (errno == 0) {
                    return SOCK_CLOSE;
                }
                return SOCK_READERROR;
            }

            if (n == 0) {
                Tcl_DStringSetLength(bufPtr, (TCL_SIZE_T)buflen);
                return SOCK_MORE;
            }
            break;

        }
    }

    if (sockPtr->tfd > 0) {
        if (ns_write(sockPtr->tfd, tbuf, (size_t)n) != n) {
            return SOCK_WRITEERROR;
        }
    } else {
        Tcl_DStringSetLength(bufPtr, (TCL_SIZE_T)(buflen + (size_t)n));
    }

    reqPtr->woff  += (size_t)n;
    reqPtr->avail += (size_t)n;

    /*
     * This driver needs raw buffer, it is binary or non-HTTP request
     */

    if ((drvPtr->opts & NS_DRIVER_NOPARSE) != 0u) {
        return SOCK_READY;
    }

    resultState = SockParse(sockPtr);

    return resultState;
}


/*----------------------------------------------------------------------
 *
 * LogBuffer --
 *
 *      Debug function to output buffer content when the provided severity is
 *      enabled. The function prints just visible characters and space as is
 *      and prints the hex code otherwise.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Writes to the system log file.
 *
 *----------------------------------------------------------------------
 */
static void
LogBuffer(Ns_LogSeverity severity, const char *msg, const char *buffer, size_t len)
{
    Tcl_DString ds;

    NS_NONNULL_ASSERT(msg != NULL);
    NS_NONNULL_ASSERT(buffer != NULL);

    if (Ns_LogSeverityEnabled(severity)) {

        Tcl_DStringInit(&ds);
        Tcl_DStringAppend(&ds, msg, TCL_INDEX_NONE);
        Tcl_DStringAppend(&ds, ": ", 2);
        (void)Ns_DStringAppendPrintable(&ds, NS_FALSE, NS_FALSE, buffer, len);

        Ns_Log(severity, "%s", ds.string);
        Tcl_DStringFree(&ds);
    }
}


/*
 *----------------------------------------------------------------------
 *
 * DeterminePeerAddrFromHeaders --
 *
 *      Inspect the request headers (in particular "x-forwarded-for")
 *      and update the client socket address (sockPtr->clientsa)
 *      accordingly. This function is used in reverse-proxy scenarios
 *      where the actual client IP address may be forwarded by one or
 *      more proxy servers.
 *
 *      Behavior:
 *      - If no valid "x-forwarded-for" header is present, the client
 *        address remains unset (zeroed).
 *      - If a single IP address is present, it is parsed directly.
 *      - If multiple addresses are present (comma-separated list),
 *        processing depends on configuration:
 *          * With trusted reverse proxies configured: process list
 *            right-to-left, skipping over trusted proxies, and take
 *            the first non-trusted, valid address.
 *          * Without trusted proxies: process left-to-right, taking
 *            the first valid (and optionally public) address.
 *      - When "skipnonpublic" is enabled, non-public addresses are
 *        ignored unless no public address is available.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *
 *      - Updates sockPtr->clientsa if a valid address was found; otherwise
 *        sets it to zero.
 *      - Emits warnings for invalid IP tokens in the header.
 *
 *----------------------------------------------------------------------
 */
static void
DeterminePeerAddrFromHeaders(Sock *sockPtr)
{
    Request    *reqPtr = sockPtr->reqPtr;
    const char *s = Ns_SetIGet(reqPtr->headers, "x-forwarded-for");

    //Ns_Log(Notice, "XXXXX DeterminePeerAddrFromHeaders sockPtr %p reqPtr %p", (void*)sockPtr, (void*)reqPtr);

    if (s != NULL && !strcasecmp(s, "unknown")) {
        s = NULL;
    }
    if (s != NULL
        && nsconf.reverseproxymode.trustedservers != NULL
        && !Ns_SockaddrTrustedReverseProxy((struct sockaddr *)&sockPtr->sa)) {
        s = NULL;
    }

    if (s != NULL) {
        int success;

        /*
         * Try to parse the whole string as an IP address,.
         */
        success = ns_inet_pton((struct sockaddr *)&sockPtr->clientsa, s);
        if (success > 0) {
            /*
             * We have a valid address. If skipping of non-public servers is
             * enabled, check if this address is public (i.e., not suited for
             * geo-location tracking etc.)
             */
            if (nsconf.reverseproxymode.skipnonpublic
                && !Ns_SockaddrPublicIpAddress((struct sockaddr *)&sockPtr->clientsa)) {
                s = NULL;
            }
        } else {
            /*
             * Parsing the IP string was not successful. Now try to process
             * the string of multiple, comma separated addresses. Since
             * strtok() might be destructive on the input string, we apply it
             * on a copy.
             */
            char *parseString = ns_strdup(s);
            char *token       = ns_strtok(parseString, ", ");

            //Ns_Log(Notice, "parse IP string <%s>", s);
           /*
             * Depending on the configuration of trusted reverse proxy
             * servers, we apply a different strategy.
             */
            if (nsconf.reverseproxymode.trustedservers != NULL) {
                /* Right-to-left walk, skipping trusted proxies */
                Ns_DList dl, *dlPtr = &dl;
                size_t   i;

                /*
                 * When trusted reverse proxies are configured, process the
                 * list of values from right to left, until an address from a
                 * non-trusted reverseproxy is found. This way, we skip
                 * trusted servers in the chain and treat the first address
                 * found as the address of the client.
                 */
                Ns_DListInit(dlPtr);

                while (token != NULL) {
                    Ns_DListAppend(dlPtr, token);
                    token = ns_strtok(NULL, ", ");
                }

                success = -1;
                for (i = dlPtr->size; i > 0; i--) {
                    token = (char *)dlPtr->data[i - 1];

                    success = ns_inet_pton((struct sockaddr *)&sockPtr->clientsa, token);
                    if (success <= 0) {
                        /*
                         * The chunk before the comma was not a valid IP address.
                         */
                        Ns_Log(Warning, "invalid content in x-forwarded-for header: '%s'", token);
                        break;
                    }
                    if (i == 1) {
                        /*
                         * The last entry, check only skipnonpublic if necessary
                         */
                        if (nsconf.reverseproxymode.skipnonpublic
                            && !Ns_SockaddrPublicIpAddress((struct sockaddr *)&sockPtr->clientsa)) {
                            Ns_Log(Debug, "... skip last non-public token %s", token);
                            success = -1;
                        }
                    } else if (!Ns_SockaddrTrustedReverseProxy((struct sockaddr *)&sockPtr->clientsa)) {

                        /*Ns_Log(Notice, "... token %s not trusted, skipnonpublic %d public %d", token,
                               nsconf.reverseproxymode.skipnonpublic,
                               Ns_SockaddrPublicIpAddress((struct sockaddr *)&sockPtr->clientsa));*/
                        /*
                         * It is not a trusted reverse proxy. Do we want to
                         * skip non-public addresses?
                         */
                        if (nsconf.reverseproxymode.skipnonpublic
                            && !Ns_SockaddrPublicIpAddress((struct sockaddr *)&sockPtr->clientsa)) {
                            Ns_Log(Debug, "... skip non-public token %s", token);
                            success = -1;
                        } else {
                            /*
                             * Accept token, since skipnonpublic is false
                             */
                            break;
                        }
                    } else {
                        Ns_Log(Debug, "... skip trusted token %s ", token);
                        success = -1;
                    }
                }
                Ns_DListFree(dlPtr);

            } else {
                /* Classical behavior: take the leftmost public IP (or first IP).
                 * No trusted severs were configured. Here we assume that the
                 * data we get from the proxy server can be trusted.
                 */
                success = -1;
                while (token != NULL) {
                    /*Ns_Log(Notice, "check token '%s' in classic case, skipnonpublic %d",
                      token, nsconf.reverseproxymode.skipnonpublic);*/

                    success = ns_inet_pton((struct sockaddr *)&sockPtr->clientsa, token);
                    if (success <= 0) {
                        /*
                         * The chunk before the comma was not a valid IP address.
                         */
                        Ns_Log(Warning, "invalid content in x-forwarded-for header: '%s'", token);
                        break;
                    }
                    if (nsconf.reverseproxymode.skipnonpublic) {
                        if (Ns_SockaddrPublicIpAddress((struct sockaddr *)&sockPtr->clientsa)) {
                            break;
                        }
                        Ns_Log(Debug, "... skipping token '%s'", token);
                        success = -1;
                    } else {
                        success = 1;
                        break;
                    }
                    /*
                     * Continue to the next token.
                     */
                    token = ns_strtok(NULL, ", ");
                }
            }
            ns_free(parseString);
        }

        Ns_Log(Debug, "x-forwarded-for: accept IP address from '%s' -> %d",
               (s == NULL ? "(null)" : s), success);

        if (success <= 0) {
            s = NULL;
        }
    }

    if (s == NULL) {
        memset(&sockPtr->clientsa, 0, sizeof(struct NS_SOCKADDR_STORAGE));
    }
}

/*
 *----------------------------------------------------------------------
 *
 * ParseStrictContentLength --
 *
 *      Parse a Content-Length style field value as a strict decimal
 *      non-negative integer.
 *
 *      This helper is intentionally stricter than general-purpose integer
 *      conversion. It accepts optional surrounding whitespace and decimal
 *      digits only. It rejects empty values, signs, negative values,
 *      non-decimal notation, trailing junk, and overflow.
 *
 *      The strictness is important for HTTP message framing: accepting
 *      multiple syntactic variants here could create parser differentials
 *      between NaviServer and peers such as reverse proxies.
 *
 * Results:
 *      NS_OK on success, with *lengthPtr set to the parsed value.
 *      NS_ERROR when the value is malformed or exceeds size_t range.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
ParseStrictContentLength(const char *s, size_t *lengthPtr)
{
    uint64_t value = 0u;
    const char *p;

    NS_NONNULL_ASSERT(s != NULL);
    NS_NONNULL_ASSERT(lengthPtr != NULL);

    /*
     * Ns_ParseHeader() already trims leading spaces after the colon,
     * but be defensive here.
     */
    while (CHARTYPE(space, *s) != 0) {
        s++;
    }

    if (*s == '\0') {
        return NS_ERROR;
    }

    /*
     * RFC-compatible strictness for framing: no sign, no hex,
     * no decimal suffixes.
     */
    for (p = s; CHARTYPE(digit, *p) != 0; p++) {
        uint64_t digit = (uint64_t)(*p - '0');

        if (value > (UINT64_MAX - digit) / 10u) {
            return NS_ERROR;
        }
        value = value * 10u + digit;
    }

    /*
     * Permit trailing whitespace, but nothing else.
     */
    while (CHARTYPE(space, *p) != 0) {
        p++;
    }
    if (*p != '\0') {
        return NS_ERROR;
    }

    if (value > (uint64_t)SIZE_MAX) {
        return NS_ERROR;
    }

    *lengthPtr = (size_t)value;
    return NS_OK;
}

/*
 *----------------------------------------------------------------------
 *
 * TransferCodingTokenEqual --
 *
 *      Compare a parsed transfer-coding token with a literal token name.
 *
 *      The input token is provided as a start pointer and explicit length,
 *      so it does not need to be NUL-terminated. The comparison is
 *      case-insensitive, as required for HTTP field values.
 *
 * Results:
 *      NS_TRUE when the token has the same length and matches the supplied
 *      token name case-insensitively; NS_FALSE otherwise.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static bool
TransferCodingTokenEqual(const char *start, size_t len, const char *token)
{
    size_t tokenLen;

    NS_NONNULL_ASSERT(start != NULL);
    NS_NONNULL_ASSERT(token != NULL);

    tokenLen = strlen(token);

    return len == tokenLen && strncasecmp(start, token, len) == 0;
}

/*
 *----------------------------------------------------------------------
 *
 * ParseRequestTransferEncoding --
 *
 *      Validate the Transfer-Encoding field value for an inbound HTTP
 *      request.
 *
 *      NaviServer currently supports only the chunked transfer coding for
 *      request bodies. Therefore this parser accepts exactly one transfer
 *      coding token, "chunked", compared case-insensitively and allowing
 *      optional surrounding whitespace. Unsupported codings, comma-separated
 *      coding lists, empty values, and parameterized field values are
 *      rejected.
 *
 *      This deliberately fail-closed policy avoids request-smuggling
 *      parser differentials. In particular, values such as "gzip, chunked",
 *      "chunked, gzip", "identity", and "chunked;foo=bar" are not accepted,
 *      since NaviServer does not implement a general transfer-coding stack.
 *
 *      This function validates the Transfer-Encoding header field value
 *      only. Chunk extensions on individual chunk-size lines are handled
 *      separately by ChunkedDecode().
 *
 * Results:
 *      NS_OK when the value is a supported chunked transfer encoding, with
 *      *chunkedPtr set to NS_TRUE.
 *
 *      NS_ERROR when the value is malformed or unsupported.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
ParseRequestTransferEncoding(const char *s, bool *chunkedPtr)
{
    const char *p, *start, *end;
    size_t      len;

    NS_NONNULL_ASSERT(s != NULL);
    NS_NONNULL_ASSERT(chunkedPtr != NULL);

    *chunkedPtr = NS_FALSE;

    p = s;
    while (CHARTYPE(space, *p) != 0) {
        p++;
    }

    start = p;

    while (*p != '\0' && CHARTYPE(space, *p) == 0) {
        /*
         * Reject parameters and coding lists.
         */
        if (*p == ';' || *p == ',') {
            return NS_ERROR;
        }
        p++;
    }

    end = p;
    len = (size_t)(end - start);

    while (CHARTYPE(space, *p) != 0) {
        p++;
    }

    if (*p != '\0') {
        return NS_ERROR;
    }

    if (!TransferCodingTokenEqual(start, len, "chunked")) {
        return NS_ERROR;
    }

    *chunkedPtr = NS_TRUE;
    return NS_OK;
}

/*
 *----------------------------------------------------------------------
 *
 * EndOfHeader --
 *
 *      Called once when the end of the HTTP request header section has
 *      been reached. At this point, the request line and all header
 *      lines have already been parsed into the Request structure.
 *
 *      This function validates and records request framing information
 *      derived from Content-Length and Transfer-Encoding. Ambiguous or
 *      unsupported framing is rejected early. In particular, requests
 *      containing both Content-Length and Transfer-Encoding are treated
 *      as malformed to avoid CL/TE parser differentials.
 *
 *      Supported request bodies are either:
 *
 *        - a valid Content-Length with a strictly parsed non-negative
 *          decimal length, or
 *
 *        - Transfer-Encoding: chunked, using exactly the supported
 *          chunked transfer coding.
 *
 *      For chunked requests, the function initializes the chunk decoder
 *      offsets. It also preserves the existing WebDAV compatibility path
 *      using X-Expected-Entity-Length, which is used by some macOS Finder
 *      clients for chunked uploads with unknown Content-Length.
 *
 *      The function also handles other header-derived request state:
 *
 *        - Expect: 100-continue
 *        - compression accept flags from Accept-Encoding
 *        - client address derivation from reverse-proxy headers
 *
 * Results:
 *      SOCK_READY when the headers are valid and request body framing
 *      state was initialized successfully.
 *
 *      SOCK_BADREQUEST when the request contains malformed, ambiguous,
 *      or unsupported framing.
 *
 *      The contentOffsetPtr argument is set to the offset immediately
 *      after the request headers.
 *
 * Side effects:
 *      Updates reqPtr->length, reqPtr->contentLength, reqPtr->expectedLength,
 *      reqPtr->chunkStartOff, reqPtr->chunkWriteOff, and selected connection
 *      flags. In error cases, disables keep-alive for the socket.
 *
 *----------------------------------------------------------------------
 */
static SockState
EndOfHeader(Sock *sockPtr, size_t *contentOffsetPtr)
{
    Request    *reqPtr;
    const char *s, *contentLengthString, *transferEncodingString;

    NS_NONNULL_ASSERT(sockPtr != NULL);
    NS_NONNULL_ASSERT(contentOffsetPtr != NULL);

    reqPtr = sockPtr->reqPtr;
    assert(reqPtr != NULL);

    /*
     * Default body offset: immediately after the header section.
     */
    *contentOffsetPtr = reqPtr->roff;

    reqPtr->chunkStartOff = 0u;
    reqPtr->chunkWriteOff = 0u;
    reqPtr->expectedLength = 0u;

    /*
     * Check for "expect: 100-continue" and clear flag in case we have
     * pipelining.
     */
    sockPtr->flags &= ~(NS_CONN_CONTINUE);
    s = sockPtr->extractedHeaderFields[NS_EXTRACTED_HEADER_EXPECT];
    if (s != NULL) {
        if (*s == '1' && *(s+1) == '0' && *(s+2) == '0' && *(s+3) == '-') {
            char *scratch = ns_strdup(s+4);

            Ns_StrToLower(scratch);
            if (STREQ(scratch, "continue")) {
                sockPtr->flags |= NS_CONN_CONTINUE;
            }
            ns_free(scratch);
        }
    }

    /*
     * Framing headers.
     */
    sockPtr->flags &= ~(NS_CONN_ENTITYTOOLARGE);

    contentLengthString =
        sockPtr->extractedHeaderFields[NS_EXTRACTED_HEADER_CONTENT_LENGTH];

    transferEncodingString = Ns_SetIGet(reqPtr->headers, "transfer-encoding");

    /*
     * CL+TE is ambiguous and request-smuggling relevant as RFC 9112 points
     * out. Reject and close.
     */
    if (contentLengthString != NULL && transferEncodingString != NULL) {
        reqPtr->parseError = "invalid request framing: both Content-Length and Transfer-Encoding are present";
        sockPtr->keep = NS_FALSE;
        return SOCK_BADREQUEST;
    }

    if (transferEncodingString != NULL) {
        bool chunked = NS_FALSE;

        if (ParseRequestTransferEncoding(transferEncodingString, &chunked) != NS_OK
            || !chunked) {
            reqPtr->parseError = "invalid or unsupported Transfer-Encoding";
            sockPtr->keep = NS_FALSE;
            return SOCK_BADREQUEST;
        }

        reqPtr->chunkStartOff = reqPtr->roff;
        reqPtr->chunkWriteOff = reqPtr->chunkStartOff;
        reqPtr->contentLength = 0u;
        reqPtr->length = 0u;

        /*
         * Preserve existing x-expected-entity-length support.
         */
        s = Ns_SetIGet(reqPtr->headers, "x-expected-entity-length");
        if (s != NULL) {
            size_t expected;

            if (ParseStrictContentLength(s, &expected) == NS_OK && expected > 0u) {
                reqPtr->expectedLength = expected;
            } else {
                reqPtr->parseError = "invalid x-expected-entity-length";
                sockPtr->keep = NS_FALSE;
                return SOCK_BADREQUEST;
            }
        }

    } else if (contentLengthString != NULL) {
        size_t length;

        if (ParseStrictContentLength(contentLengthString, &length) != NS_OK) {
            reqPtr->parseError = "invalid Content-Length";
            sockPtr->keep = NS_FALSE;
            return SOCK_BADREQUEST;
        }

        reqPtr->length = length;
        reqPtr->contentLength = length;

        /*
         * Handle too large input requests. Preserve the existing behavior:
         * mark it and let the Expect: 100-continue path short-circuit, or
         * let later request handling generate the application-visible error.
         */
        if (reqPtr->length > (size_t)sockPtr->drvPtr->maxinput) {
            sockPtr->keep = NS_FALSE;
            sockPtr->flags |= NS_CONN_ENTITYTOOLARGE;
        }
    }

    /*
     * Compression format handling: preserve existing behavior.
     */
    sockPtr->flags &= ~(NS_CONN_ZIPACCEPTED|NS_CONN_BROTLIACCEPTED);

    s = Ns_SetIGet(reqPtr->headers, "accept-encoding");
    if (s != NULL) {
        bool gzipAccept, brotliAccept;

        NsParseAcceptEncoding(reqPtr->request.version, s, &gzipAccept, &brotliAccept);
        if (gzipAccept || brotliAccept) {
            s = Ns_SetIGet(reqPtr->headers, "range");
            if (s == NULL) {
                if (gzipAccept) {
                    sockPtr->flags |= NS_CONN_ZIPACCEPTED;
                }
                if (brotliAccept) {
                    sockPtr->flags |= NS_CONN_BROTLIACCEPTED;
                }
            }
        }
    }

    /*
     * Preserve existing reverse-proxy peer-address derivation.
     */
    DeterminePeerAddrFromHeaders(sockPtr);

    return SOCK_READY;
}

/*
 *----------------------------------------------------------------------
 *
 * ClientHelloSni --
 *
 *      Extract a bounded, printable DNS hostname from a complete TLS
 *      ClientHello in the first record. Unsupported or malformed input
 *      simply has no SNI diagnostic; it is still rejected by the driver.
 *
 * Results:
 *      True when hostname contains a NUL-terminated SNI name (max 253 bytes).
 *
 * Side effects:
 *      Writes hostname on success.
 *
 *----------------------------------------------------------------------
 */
static bool
ClientHelloSni(const unsigned char *bytes, size_t length, char *hostname)
{
    size_t end, offset, n, extensionsEnd;

#define SNI_U16(p) (((size_t)(p)[0] << 8) | (size_t)(p)[1])

    if (length < 9u || bytes[0] != 22u || bytes[1] != 3u
        || bytes[5] != 1u) {
        return NS_FALSE;
    }
    end = 5u + SNI_U16(bytes + 3);
    if (end > length || end < 9u) {
        return NS_FALSE;
    }
    n = ((size_t)bytes[6] << 16) | ((size_t)bytes[7] << 8) | bytes[8];
    if (n > end - 9u || n < 35u) {
        return NS_FALSE;
    }
    end = 9u + n;
    offset = 43u; /* Handshake header, legacy version and random. */
    n = bytes[offset++];
    if (n > end - offset) {
        return NS_FALSE;
    }
    offset += n;
    if (end - offset < 2u) {
        return NS_FALSE;
    }
    n = SNI_U16(bytes + offset);
    offset += 2u;
    if (n < 2u || n % 2u != 0u || n > end - offset) {
        return NS_FALSE;
    }
    offset += n;
    if (offset == end) {
        return NS_FALSE;
    }
    n = bytes[offset++];
    if (n == 0u || n > end - offset) {
        return NS_FALSE;
    }
    offset += n;
    if (end - offset < 2u) {
        return NS_FALSE;
    }
    n = SNI_U16(bytes + offset);
    offset += 2u;
    if (n != end - offset) {
        return NS_FALSE;
    }
    extensionsEnd = end;
    while (extensionsEnd - offset >= 4u) {
        size_t type = SNI_U16(bytes + offset), extensionEnd;

        n = SNI_U16(bytes + offset + 2u); offset += 4u;
        if (n > extensionsEnd - offset) {
            return NS_FALSE;
        }
        extensionEnd = offset + n;
        if (type == 0u) {
            if (n < 5u || SNI_U16(bytes + offset) != n - 2u) {
                return NS_FALSE;
            }
            offset += 2u;
            while (extensionEnd - offset >= 3u) {
                unsigned int nameType = bytes[offset];
                n = SNI_U16(bytes + offset + 1u); offset += 3u;
                if (n > extensionEnd - offset) {
                    return NS_FALSE;
                }
                if (nameType == 0u) {
                    size_t i;
                    if (n == 0u || n > 253u) {
                        return NS_FALSE;
                    }
                    for (i = 0u; i < n; i++) {
                        unsigned char c = bytes[offset + i];

                        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                              || (c >= '0' && c <= '9') || c == '-' || c == '.')) {
                            return NS_FALSE;
                        }
                    }
                    memcpy(hostname, bytes + offset, n);
                    hostname[n] = '\0';
                    return NS_TRUE;
                }
                offset += n;
            }
            return NS_FALSE;
        }
        offset = extensionEnd;
    }
    return NS_FALSE;
#undef SNI_U16
}

/*----------------------------------------------------------------------
 *
 * SockParse --
 *
 *      Construct the given conn by parsing input buffer until end of
 *      headers.  Return SOCK_READY when finished parsing.
 *
 * Results:
 *      SOCK_READY:  Conn is ready for processing.
 *      SOCK_MORE:   More input is required.
 *      SOCK_ERROR:  Malformed request.
 *      SOCK_BADREQUEST
 *      SOCK_BADHEADER
 *      SOCK_TOOMANYHEADERS
 *
 * Side effects:
 *      An Ns_Request and/or Ns_Set may be allocated.
 *      Ns_Conn buffer management offsets updated.
 *
 *----------------------------------------------------------------------
 */
static SockState
SockParse(Sock *sockPtr)
{
    const Tcl_DString  *bufPtr;
    const Driver       *drvPtr;
    Request            *reqPtr;
    char                save;
    SockState           result;

    NS_NONNULL_ASSERT(sockPtr != NULL);
    drvPtr = sockPtr->drvPtr;

    NsUpdateProgress((Ns_Sock *) sockPtr);

    reqPtr = sockPtr->reqPtr;
    bufPtr = &reqPtr->buffer;

    /*
     * Keep a possible ClientHello intact across socket reads. Bound the
     * diagnostic read to one TLS plaintext record; existing receive timeout
     * and buffer limits still apply. Never parse TLS bytes as HTTP lines.
     */
    if (reqPtr->roff == 0u && bufPtr->length > 0
        && (unsigned char)bufPtr->string[0] == 22u) {
        const unsigned char *b = (const unsigned char *)bufPtr->string;
        size_t length = (size_t)bufPtr->length;

        if (length < 3u) return SOCK_MORE;
        if (b[1] == 3u && b[2] == 1u) {
            size_t recordLength;
            if (length < 5u) return SOCK_MORE;
            recordLength = ((size_t)b[3] << 8) | b[4];
            if (recordLength <= 16384u && length < 5u + recordLength) {
                return SOCK_MORE;
            }
            return SOCK_BADREQUEST;
        }
    }

    /*
     * Scan lines (header) until start of content (body-part)
     */

    while (reqPtr->coff == 0u) {
        char *s, *e;
        size_t cnt;

        /*
         * Find the next header line.
         */
        s = bufPtr->string + reqPtr->roff;

        /*
         * HTTP/2 prior-knowledge clients send this preface before frames.
         * Recognize the complete signature before the HTTP/1 parser treats
         * PRI's asterisk target as a malformed request. Keep matching partial
         * prefixes intact across reads; no additional buffer is needed.
         */
        if (reqPtr->request.line == NULL && reqPtr->avail > 0u && s[0] == 'P') {
            static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
            const size_t prefaceLength = sizeof(preface) - 1u;

            if (memcmp(s, preface, MIN(reqPtr->avail, prefaceLength)) == 0) {
                if (reqPtr->avail < prefaceLength) {
                    return SOCK_MORE;
                }
                reqPtr->parseError = "received HTTP/2 connection preface on an HTTP/1 connection";
                return SOCK_BADREQUEST;
            }
        }
        e = memchr(s, INTCHAR('\n'), reqPtr->avail);

        if (unlikely(e == NULL)) {
            /*
             * Input not yet newline terminated - request more data.
             */
            return SOCK_MORE;
        }

        /*
         * Check for max single line overflows.
         *
         * Previous versions if the driver returned here directly an
         * error code, which was handled via HTTP error message
         * provided via SockError(). However, the SockError() handling
         * closes the connection immediately. This has the
         * consequence, that the HTTP client might never see the error
         * message, since the request was not yet fully transmitted,
         * but it will see a "broken pipe: 13" message instead. We
         * read now the full request and return the message via
         * ConnRunRequest().
         */

        if (unlikely((e - s) > drvPtr->maxline)) {
            sockPtr->keep = NS_FALSE;
            sockPtr->flags = reqPtr->request.line == NULL
                ? NS_CONN_REQUESTURITOOLONG : NS_CONN_LINETOOLONG;
            reqPtr->overlongLineLength = (size_t)(e - s);
        }

        /*
         * Update next read pointer to end of this line.
         */
        cnt = (size_t)(e - s) + 1u;
        reqPtr->roff  += cnt;
        reqPtr->avail -= cnt;

        /*
         * Adjust end pointer to the last content character before the line
         * terminator.
         */
        if (likely(e > s) && likely(*(e-1) == '\r')) {
            --e;
        }

        /*
         * Ignore leading empty lines while expecting a request line (RFC
         * 9112, section 2.2). Bound them to 16 bytes (eight CRLFs). roff
         * persists across reads, so splitting the input cannot reset the
         * limit. Bare LF is accepted like other line terminators here.
         * Once a request line exists, an empty line ends the headers.
         */
        if (unlikely(e == s) && reqPtr->request.line == NULL) {
            if (reqPtr->roff > 16u) {
                return SOCK_BADREQUEST;
            }
            continue;
        }

        /*
         * Check for end of headers in case we have not done it yet.
         */
        if (unlikely(e == s) && (reqPtr->coff == 0u)) {
            /*
             * We are at end of headers.
             */
            if (CheckSingletonHeaderFields(sockPtr) == NS_ERROR) {
                return SOCK_BADREQUEST;
            }
            /*Ns_Log(Notice, "Extracted HOST <%s>",
              sockPtr->extractedHeaderFields[NS_EXTRACTED_HEADER_HOST]);*/

            {
                SockState endOfHeaderState;

                endOfHeaderState = EndOfHeader(sockPtr, &reqPtr->coff);
                if (endOfHeaderState != SOCK_READY) {
                    return endOfHeaderState;
                }
            }

            if (Ns_LogSeverityEnabled(Ns_LogRequestDebug)) {
                Tcl_DString ds;

                Tcl_DStringInit(&ds);
                Ns_SetFormat(&ds, reqPtr->headers, NS_TRUE, "  ", ": ");
                Ns_Log(Ns_LogRequestDebug, "received %s", ds.string);
                Tcl_DStringFree(&ds);
            }

            /*
             * In cases the client sent "expect: 100-continue", report back that
             * everything is fine with the headers.
             */
            if ((sockPtr->flags & NS_CONN_CONTINUE) != 0u) {

                Ns_Log(Ns_LogRequestDebug, "honoring 100-continue");

                /*
                 * In case, the request entity (body) was too large, we can
                 * return immediately the error message, when the client has
                 * flagged this via "Expect:". Otherwise we have to read the
                 * full request (although it is too large) to drain the
                 * channel. Otherwise, the server might close the connection
                 * *before* it has received full request with its body from
                 * the client. We just keep the flag and let
                 * Ns_ConnRunRequest() handle the error message.
                 */
                if ((sockPtr->flags & NS_CONN_ENTITYTOOLARGE) != 0u) {
                    Ns_Log(Ns_LogRequestDebug, "100-continue: entity too large");

                    return SOCK_ENTITYTOOLARGE;

                    /*
                     * We have no other error message flagged (future ones
                     * have to be handled here).
                     */
                } else {
                    struct iovec iov[1];
                    ssize_t      sent;
                    static const char continueResponse[] = "HTTP/1.1 100 Continue\r\n\r\n";

                    /*
                     * Reply with "100 continue".
                     */
                    Ns_Log(Ns_LogRequestDebug, "100-continue: reply CONTINUE");
                    NsAddNslogEntry(sockPtr, 100, NULL, NULL);
                    Ns_Log(Debug, "**** 100-continue line <%s>", sockPtr->reqPtr->request.line);

                    ns_iov_set(&iov[0], continueResponse, sizeof(continueResponse) - 1);
                    sent = Ns_SockSendBufs((Ns_Sock *)sockPtr, iov, 1,
                                           NULL, 0u);
                    if (sent != (ssize_t)iov[0].iov_len) {
                        Ns_Log(Warning, "could not deliver response: 100 Continue");
                        /*
                         * Should we bail out here?
                         */
                    }
                }
            }
        } else {
            /*
             * We have the request-line or a header line to process.
             */
            save = *e;
            *e = '\0';

            if (unlikely(reqPtr->request.line == NULL)) {
                /*
                 * There is no request-line set. The received line must the
                 * the request-line.
                 */
                Ns_Log(DriverDebug, "SockParse (%d): parse request line <%s>", sockPtr->sock, s);

                if (NsParseRequest(&reqPtr->request, s, (size_t)(e-s), &reqPtr->parseError) == NS_ERROR) {
                    *e = save;
                    /*
                     * Invalid request.
                     */
                    return SOCK_BADREQUEST;
                }

                /*
                 * HTTP 0.9 did not have an HTTP-version number or request headers
                 * and no empty line terminating the request header.
                 */
                if (unlikely(reqPtr->request.version < 1.0)) {
                    /*
                     * Pre-HTTP/1.0 request.
                     */
                    reqPtr->coff = reqPtr->roff;
                    reqPtr->preHttp10 = NS_TRUE;
                }

            } else if (Ns_ParseHeader(reqPtr->headers, s, NULL, NULL) != NS_OK) {
                /*
                 * Invalid header.
                 */
                return SOCK_BADHEADER;

            } else {
                /*
                 * Check for max number of headers
                 */

                if (unlikely(Ns_SetSize(reqPtr->headers) > (size_t)drvPtr->maxheaders)) {
                    Ns_Log(DriverDebug, "SockParse (%d): maxheaders reached of %d bytes",
                           sockPtr->sock, drvPtr->maxheaders);
                    return SOCK_TOOMANYHEADERS;
                }
            }

            *e = save;
        }
    }

    if (unlikely(reqPtr->request.line == NULL)) {
        /*
         * We are at end of headers, but we have not parsed a request line
         * (maybe just two linefeeds).
         */
        return SOCK_BADREQUEST;
    }


    /*
     * We are in the request body.
     */
    assert(reqPtr->coff > 0u);
    assert(reqPtr->request.line != NULL);

    /*
     * Check if all content has arrived.
     */
    Ns_Log(DriverDebug, "=== length < avail (length %" PRIuz
           ", avail %" PRIuz ") tfd %d tfile %p chunkStartOff %" PRIuz,
           reqPtr->length, reqPtr->avail, sockPtr->tfd,
           (void *)sockPtr->tfile, reqPtr->chunkStartOff);

    if (reqPtr->chunkStartOff != 0u) {
        /*
         * Chunked encoding was provided.
         */
        SockState chunkState;
        size_t    currentContentLength;

        chunkState = ChunkedDecode(reqPtr, NS_TRUE);
        //Ns_Log(Notice, "DEBUG ChunkedDecode returned %s", SockStateString(chunkState));
        currentContentLength = reqPtr->chunkWriteOff - reqPtr->coff;

        /*
         * Standard chunked completion requires the zero-size terminating chunk.
         *
         * Compatibility exception: macOS Finder/WebDAV can send
         * X-Expected-Entity-Length and omit the terminating zero chunk. In this
         * mode, accept once the decoded body length reaches the expected value.
         */
        if (chunkState == SOCK_MORE) {
            if (reqPtr->expectedLength != 0u
                && currentContentLength >= reqPtr->expectedLength) {
                chunkState = SOCK_READY;
            } else {
                return SOCK_MORE;
            }
        } else if (chunkState != SOCK_READY) {
            return chunkState;
        }

        /*
         * ChunkedDecode has enough data.
         */
        reqPtr->length = (size_t)currentContentLength;
    }

    if (reqPtr->avail < reqPtr->length) {
        Ns_Log(DriverDebug, "SockRead wait for more input");
        /*
         * Wait for more input.
         */
        return SOCK_MORE;
    }

    Ns_Log(Dev, "=== all required data is available (avail %" PRIuz", length %" PRIuz ", "
           "readahead %" TCL_LL_MODIFIER "d maxupload %" TCL_LL_MODIFIER "d) tfd %d",
           reqPtr->avail, reqPtr->length, drvPtr->readahead, drvPtr->maxupload,
           sockPtr->tfd);

    /*
     * We have all required data in the receive buffer or in a temporary file.
     *
     * - Uploads > "readahead": these are put into temporary files.
     *
     * - Uploads > "maxupload": these are put into temporary files
     *   without mmapping, no content parsing will be performed in memory.
     */
    result = SOCK_READY;

    if (sockPtr->tfile != NULL) {
        reqPtr->content = NULL;
        reqPtr->next = NULL;
        reqPtr->avail = 0u;
        Ns_Log(DriverDebug, "content spooled to file: size %" PRIdz ", file %s",
               reqPtr->length, sockPtr->tfile);
        /*
         * Nothing more to do, return via SOCK_READY;
         */
    } else {

        /*
         * Uploads < "maxupload" are spooled to files and mmapped in order to
         * provide the usual interface via [ns_conn content].
         */
        if (sockPtr->tfd > 0) {
#ifdef _WIN32
            /*
             * For _WIN32, tfd should never be set, since tfd-spooling is not
             * implemented for windows.
             */
            assert(0);
#else
            int prot = PROT_READ | PROT_WRITE;
            /*
             * Add a byte to make sure, the string termination with \0 below falls
             * always into the mmapped area. On some older OSes this might lead to
             * crashes when we hitting page boundaries.
             */
            ssize_t rc = ns_write(sockPtr->tfd, "\0", 1);
            if (rc == -1) {
                Ns_Log(Error, "socket: could not append terminating 0-byte");
            }
            sockPtr->tsize = reqPtr->length + 1;
            sockPtr->taddr = mmap(0, sockPtr->tsize, prot, MAP_PRIVATE,
                                  sockPtr->tfd, 0);
            if (sockPtr->taddr == MAP_FAILED) {
                sockPtr->taddr = NULL;
                result = SOCK_ERROR;

            } else {
                reqPtr->content = sockPtr->taddr;
                Ns_Log(Debug, "content spooled to mmapped file: readahead=%"
                       TCL_LL_MODIFIER "d, filesize=%" PRIdz,
                       drvPtr->readahead, sockPtr->tsize);
            }
#endif
        } else {
            /*
             * Set the content the begin of the remaining buffer (content offset).
             * This happens as well when reqPtr->contentLength is 0, but it is
             * needed for chunked input processing.
             */
            reqPtr->content = bufPtr->string + reqPtr->coff;
            Ns_Log(DriverDebug, "driver sets  reqPtr->content (len %zu) to '%s'", reqPtr->contentLength, reqPtr->content);
        }
        reqPtr->next = reqPtr->content;

        /*
         * Add a terminating NUL character. The content might be from the receive
         * buffer (Tcl_DString) or from the mmapped file. Non-mmapped files are handled
         * above.
         */
        if (reqPtr->length > 0u) {
            Ns_Log(DriverDebug, "SockRead adds null terminating character at content[%" PRIuz "]", reqPtr->length);

            reqPtr->savedChar = reqPtr->content[reqPtr->length];
            reqPtr->content[reqPtr->length] = '\0';
            if (sockPtr->taddr == NULL) {
                LogBuffer(DriverDebug, "UPDATED BUFFER", sockPtr->reqPtr->buffer.string, (size_t)reqPtr->buffer.length);
            }
        }
    }

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * NormalizeHostEntry --
 *
 *      Normalize a Host header field into canonical "host:port" form.
 *
 *      The function parses the provided host string, removes optional
 *      syntactic variations, and ensures that a port is always present.
 *      In particular:
 *
 *        - The host is parsed into hostname and optional port using
 *          Ns_HttpParseHost2().
 *
 *        - Trailing dots in DNS names (fully qualified domain names)
 *          are removed.
 *
 *        - If no port is provided, the driver's default port is appended.
 *
 *        - For IP-literal addresses (e.g., "[::1]"), surrounding brackets
 *          are preserved and correctly restored after parsing.
 *
 *        - If a port is provided, the host string is rewritten to ensure
 *          a consistent "host:port" representation.
 *
 *      When requestPtr is provided and refers to a plain request, the
 *      parsed host and port are stored in the request structure.  Any
 *      previously set host value is replaced.
 *
 * Results:
 *      NS_TRUE  on successful parsing and normalization.
 *      NS_FALSE if the host header could not be parsed.
 *
 * Side effects:
 *      The content of hostDs is modified in place to contain the
 *      normalized "host:port" string.
 *
 *      When requestPtr is non-NULL and refers to a plain request,
 *      requestPtr->host and requestPtr->port are updated.
 *
 *      A warning is logged when replacing an already set request host.
 *
 *----------------------------------------------------------------------
 */
static bool
NormalizeHostEntry(Tcl_DString *hostDs, Driver *drvPtr, Ns_Request *requestPtr)
{
    const char *hostStartConst, *portStartConst;
    char *end;
    bool  success = NS_TRUE;

    NS_NONNULL_ASSERT(hostDs != NULL);
    NS_NONNULL_ASSERT(drvPtr != NULL);

    Ns_Log(Debug, "NormalizeHostEntry <%s> reqPtr %p", hostDs->string, (void*)requestPtr);

    if (!Ns_HttpParseHost2(hostDs->string, NS_FALSE,
                           &hostStartConst,
                           &portStartConst, &end)) {
        success = NS_FALSE;
    } else {
        bool   ipLiteral, stripDot = NS_FALSE;
        size_t hostlen;
        char  *base =  hostDs->string;
        char  *hostStart = base + (hostStartConst - base);
        char  *portStart = portStartConst != NULL ? base + (portStartConst - hostDs->string) : NULL;

        /*
         * Remove trailing dot of host header field, since RFC 2976 allows fully
         * qualified "absolute" DNS names in host fields (see e.g. §3.2.2).
         *
         */
        hostlen = strlen(hostStart);

        if (hostStart[hostlen-1] == '.') {
            hostStart[hostlen-1] = 0;
            stripDot = NS_TRUE;
        }

        /*
         * For proxy and CONNECT requests, we have host and port already set. Leave
         * host and port as it is.
         */
        if (requestPtr != NULL && requestPtr->requestType == NS_REQUEST_TYPE_PLAIN) {

            //assert(requestPtr->host == NULL);
            if (requestPtr->host != NULL) {
                Ns_Log(Warning, "NormalizeHostEntry called with host already set to '%s'"
                       " in a plain request (new host header '%s')", requestPtr->host, hostDs->string);
                ns_free_const(requestPtr->host);
            }

            requestPtr->host = ns_strdup(hostStart);
            requestPtr->port = (portStart != NULL
                                ? (unsigned short)strtol(portStart, NULL, 10)
                                : drvPtr->port);
        }

        /*
         * In IP-literal notation, we have to care about surrounding square
         * braces.
         */
        ipLiteral = (hostStart != hostDs->string);

        if (portStart == NULL) {
            /*
             * No port provided
             */
            if (ipLiteral) {
                /*
                 * Undo NUL chars from Ns_HttpParseHost2, do not check for last
                 * character.
                 */
                hostDs->string[hostDs->length - 1] = ']';
            } else {
                /*
                 * Dropped dot at end of hostname.
                 */
                if (stripDot) {
                    Tcl_DStringSetLength(hostDs, hostDs->length - 1);
                }
            }
            Ns_DStringPrintf(hostDs, ":%hu", drvPtr->port);
        } else {
            /*
             * Port provided.
             */
            *(portStart-1) = ':';
            if (ipLiteral) {
                /*
                 * Undo NUL chars from Ns_HttpParseHost2, do not check for last
                 * character.
                 */
                *(portStart -2) = ']';
            } else {
                if (stripDot) {
                    /*
                     * Dropped dot at end of hostname.
                     */
                    memmove(portStart-2, portStart-1,
                            (size_t)(hostDs->length + 1 - (portStart - hostDs->string)));
                    Tcl_DStringSetLength(hostDs, hostDs->length - 1);
                }
            }
        }
    }

    return success;
}

/*
 *----------------------------------------------------------------------
 *
 * DriverLookupHost --
 *
 *      Lookup the specified hostname in the virtual hosts mapping table.
 *
 * Results:
 *      ServerMap entry or NULL.
 *
 * Side effects:
 *
 *      None.
 *
 *----------------------------------------------------------------------
 */
static const ServerMap *
DriverLookupHost(Tcl_DString *hostDs, Ns_Request *requestPtr, Driver *drvPtr)
{
    const ServerMap     *result = NULL;
    const Tcl_HashEntry *hPtr;

    NS_NONNULL_ASSERT(hostDs != NULL);
    NS_NONNULL_ASSERT(drvPtr != NULL);

    Ns_Log(Debug, "driver lookup parse <%s>", hostDs->string);

    /*
     * From which driver we get get the ServerMap entries. "provider" is
     * currently just used by the H3 module, which uses the configuration data
     * from an HTTPS driver.
     */
    if (drvPtr->provider != NULL) {
        drvPtr = drvPtr->provider;
    }
    if (!NormalizeHostEntry(hostDs, drvPtr, requestPtr)) {
        Ns_Log(Warning, "Cannot parse provided host header field <%s>", hostDs->string);
        return NULL;
    }

    /*
     * Convert the normalized host header field to lowercase before hash
     * lookup.
     */
    Ns_StrToLower(hostDs->string);
    Ns_Log(Debug, "host table lookup <%s>", hostDs->string);

    hPtr = Tcl_FindHashEntry(&drvPtr->hosts, hostDs->string);
    Ns_Log(Debug, "DriverLookupHost module '%s' host '%s' => %p",
           drvPtr->moduleName, hostDs->string, (const void*)hPtr);

    if (hPtr != NULL) {
        /*
         * Request with provided host header field could be resolved against a
         * certain server.
         */
        result = Tcl_GetHashValue(hPtr);

    } else {
        /*
         * Host header field content is not found in the mapping table.
         */
        Ns_Log(Debug,
               "cannot lookup host header content '%s' in virtual hosts "
               "table of driver '%s', fall back to default "
               "(default mapping or driver data)",
               hostDs->string, drvPtr->moduleName);

        if (Ns_LogSeverityEnabled(Debug)) {
            Tcl_HashEntry  *hPtr2;
            Tcl_HashSearch  search;

            hPtr2 = Tcl_FirstHashEntry(&drvPtr->hosts, &search);
            while (hPtr2 != NULL) {
                Ns_Log(Notice, "... host entry: '%s'",
                       (char *)Tcl_GetHashKey(&drvPtr->hosts, hPtr2));
                hPtr2 = Tcl_NextHashEntry(&search);
            }
        }
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_DriverGetServerCtx --
 *
 *      Return a shared TLS context for a mapped server of a plaintext/STARTTLS
 *      driver. Initialize the context on first use and publish it to all host
 *      aliases of the server, without assuming driver->arg is an NsTLSConfig.
 *      The returned context is borrowed and remains valid for the process
 *      lifetime; callers must not free or mutate it.
 *
 * Results:
 *      TCL_OK with the context in *ctxPtr, or TCL_ERROR with a diagnostic in
 *      interp and *ctxPtr set to NULL.
 *
 * Side effects:
 *      Invokes initProc under the context-cache lock on first use. Successful
 *      initialization transfers ownership of the context to the driver and
 *      updates its host mappings. Failed initialization is not cached.
 *
 *----------------------------------------------------------------------
 */

int
Ns_DriverGetServerCtx(Ns_Driver *driver, const char *server, Tcl_Interp *interp,
                     Ns_DriverServerCtxInitProc *initProc, void *arg,
                     NS_TLS_SSL_CTX **ctxPtr)
{
    Driver *drvPtr = (Driver *)driver;
    Tcl_HashSearch search;
    Tcl_HashEntry *hPtr;
    ServerMap *selected = NULL;
    int result = TCL_ERROR;

    *ctxPtr = NULL;
    /* Implicit TLS has separate SNI and dynamic-host initialization paths. */
    if ((drvPtr->opts & NS_DRIVER_SSL) != 0u) {
        Tcl_SetObjResult(interp, Tcl_NewStringObj("driver context API requires a plaintext/STARTTLS driver", TCL_INDEX_NONE));
        return TCL_ERROR;
    }
    Ns_MutexLock(&contextLock);
    for (hPtr = Tcl_FirstHashEntry(&drvPtr->hosts, &search); hPtr != NULL;
         hPtr = Tcl_NextHashEntry(&search)) {
        ServerMap *mapPtr = Tcl_GetHashValue(hPtr);
        if (STREQ(mapPtr->servPtr->server, server)) {
            selected = mapPtr;
            break;
        }
    }
    if (selected == NULL) {
        Tcl_SetObjResult(interp, Tcl_ObjPrintf("server '%s' is not mapped by driver '%s'", server, driver->moduleName));
    } else if (selected->ctx != NULL) {
        *ctxPtr = selected->ctx;
        result = TCL_OK;
    } else {
        NS_TLS_SSL_CTX *ctx = NULL;
        result = initProc(interp, arg, &ctx);
        if (result == TCL_OK && ctx == NULL) {
            Tcl_SetObjResult(interp, Tcl_NewStringObj("TLS context initializer returned no context", TCL_INDEX_NONE));
            result = TCL_ERROR;
        }
        if (result == TCL_OK) {
            for (hPtr = Tcl_FirstHashEntry(&drvPtr->hosts, &search); hPtr != NULL;
                 hPtr = Tcl_NextHashEntry(&search)) {
                ServerMap *mapPtr = Tcl_GetHashValue(hPtr);
                if (mapPtr->servPtr == selected->servPtr) {
                    mapPtr->ctx = ctx;
                }
            }
            *ctxPtr = ctx;
        }
    }
    Ns_MutexUnlock(&contextLock);
    return result;
}

# ifdef HAVE_OPENSSL_EVP_H
/*
 *----------------------------------------------------------------------
 *
 * NsDriverLookupHostCtx --
 *
 *      Lookup the NS_TLS_SSL_CTX matching to hostName. This function is only
 *      called in https drivers, where SNI can be used.
 *
 * Results:
 *      NS_TLS_SSL_CTX entry or NULL.
 *
 * Side effects:
 *
 *      None.
 *
 *----------------------------------------------------------------------
 */

NS_TLS_SSL_CTX *
NsDriverLookupHostCtx(Tcl_DString *hostDs, const char *hostName, Ns_Driver *drvPtr)
{
    const ServerMap *mapPtr;
    Driver *driver = (Driver *)drvPtr;

    NS_NONNULL_ASSERT(hostDs != NULL);
    NS_NONNULL_ASSERT(drvPtr != NULL);

    mapPtr = DriverLookupHost(hostDs, NULL, driver);

    if (mapPtr == NULL && hostName != NULL) {
        const char *vhostcertificates, *section = driver->path;

        /*
         * Try to get from the driver the value of the configuration variable
         * "vhostcertificates".
         */
        vhostcertificates = Ns_NullIfEmpty(Ns_ConfigString(section, "vhostcertificates", ""));
        Ns_Log(Debug, "SSL_serverNameCB %s/vhostcertificates -> '%s'", section, vhostcertificates);

        if (vhostcertificates != NULL) {
            Tcl_DString  dsCertFile, dsKeyFile;
            Tcl_DString *dsCertPtr = &dsCertFile;
            Tcl_DString *dsKeyPtr  = &dsKeyFile;
            NsServer    *servPtr   = driver->servPtr;
            struct stat  st;
            const char  *keyFile   = NULL;

            if (servPtr == NULL && driver->defMapPtr != NULL) {
                servPtr = driver->defMapPtr->servPtr;
            }

            Tcl_DStringInit(dsCertPtr);
            Tcl_DStringAppend(dsCertPtr, vhostcertificates, TCL_INDEX_NONE);
            Tcl_DStringAppend(dsCertPtr, "/", 1);
            Tcl_DStringAppend(dsCertPtr, hostName, TCL_INDEX_NONE);
            Tcl_DStringAppend(dsCertPtr, ".pem", 4);

            if (stat(dsCertPtr->string, &st) != 0) {
                Ns_Log(Notice,
                       "SSL_serverNameCB certificate file does not exist: '%s'",
                       dsCertPtr->string);

            } else if (servPtr == NULL) {
                Ns_Log(Notice,
                       "SSL_serverNameCB driver %s has no configured defaultserver, "
                       "ignoring vhostcertificates",
                       section);

            } else {
                NS_TLS_SSL_CTX *ctx = NULL;
                int             result;
                const char     *clientcafile = NULL, *clientcapath = NULL, *configValue;
                NsTLSConfig    *dc = drvPtr->arg;

                assert(dc != NULL);

                /*
                 * Look for optional separate private key:
                 *   <vhostcertificates>/<hostName>.key
                 */
                Tcl_DStringInit(dsKeyPtr);
                Tcl_DStringAppend(dsKeyPtr, vhostcertificates, TCL_INDEX_NONE);
                Tcl_DStringAppend(dsKeyPtr, "/", 1);
                Tcl_DStringAppend(dsKeyPtr, hostName, TCL_INDEX_NONE);
                Tcl_DStringAppend(dsKeyPtr, ".key", 4);

                if (stat(dsKeyPtr->string, &st) == 0) {
                    keyFile = dsKeyPtr->string;
                    Ns_Log(Debug,
                           "SSL_serverNameCB key file exists: '%s'",
                           keyFile);
                } else {
                    Ns_Log(Debug,
                           "SSL_serverNameCB key file does not exist, "
                           "using combined PEM semantics: '%s'",
                           dsKeyPtr->string);
                }

                Ns_Log(Debug,
                       "SSL_serverNameCB certificate file exists: '%s' key '%s'",
                       dsCertPtr->string,
                       (keyFile != NULL) ? keyFile : "<cert>");

                configValue = Ns_ConfigGetValue(section, "clientcafile");
                if (configValue != NULL) {
                    clientcafile = Ns_ConfigFilename(section, "clientcafile", 12,
                                                     nsconf.home, configValue, NS_TRUE, NS_TRUE);
                }
                configValue = Ns_ConfigGetValue(section, "clientcapath");
                if (configValue != NULL) {
                    clientcapath = Ns_ConfigFilename(section, "clientcapath", 12,
                                                     nsconf.home, configValue, NS_TRUE, NS_TRUE);
                }

                result = Ns_TLS_CtxServerCreateCfg(NULL,
                                                   dsCertPtr->string, keyFile,
                                                   clientcafile, clientcapath,
                                                   dc->clientCertMode,
                                                   Ns_ConfigGetValue(section, "ciphers"),
                                                   Ns_ConfigGetValue(section, "ciphersuites"),
                                                   Ns_ConfigGetValue(section, "protocols"),
                                                   "http/1.1",
                                                   NULL,
                                                   0u,
                                                   &ctx);

                Ns_Log(Debug, "SSL_serverNameCB load cert -> ctx %p", (void*)ctx);
                if (clientcafile != NULL) {
                    ns_free_const(clientcafile);
                }
                if (clientcapath != NULL) {
                    ns_free_const(clientcapath);
                }

                if (result == TCL_OK) {
                    Tcl_DString dsHostPort, *dsHostPortPtr = &dsHostPort;

                    Ns_Log(Notice,
                           "SSL_serverNameCB certificate loaded: '%s' key '%s'",
                           dsCertPtr->string,
                           (keyFile != NULL) ? keyFile : "<cert>");

                    /*
                     * We need here just the TLS_Ctx, and not the full server
                     * init as in nsssl as provided by Ns_TLS_CtxServerInit(),
                     * with "app_data" as (NsSSLConfig *drvCfgPtr;) ?
                     */
                    assert(ctx != NULL);

                    Tcl_DStringInit(dsHostPortPtr);
                    (void) Ns_DStringPrintf(dsHostPortPtr, "%s:%hu", hostName, driver->port);

                    /*
                     * Register this name to be used with the configure or
                     * default server. Since this happens in a driver thread,
                     * no lock is required, even when with multiple driver
                     * threads, since these have different driver structures.
                     */
                    Tcl_DStringSetLength(dsCertPtr, 0);
                    mapPtr = ServerMapEntryAdd(dsCertPtr, dsHostPortPtr->string,
                                               servPtr,
                                               driver, ctx, NS_FALSE);

                    Tcl_DStringFree(dsHostPortPtr);
                }
                Tcl_DStringFree(dsKeyPtr);
            }
            Tcl_DStringFree(dsCertPtr);
        }
    }

    return (mapPtr != NULL) ? mapPtr->ctx : NULL;
}
# endif /* HAVE_OPENSSL_EVP_H */

/*
 *----------------------------------------------------------------------
 *
 * CheckSingletonHeaderFields --
 *
 *      Check if the singleton request header fields are provided only once.
 *      Certain header field values, which are often used are extracted into
 *      "extractedHeaderFields".
 *
 *      Note that these strings are only guaranteed to be correct as long the
 *      underlying Ns_Set is not changed. This typically the case just in the
 *      driver.
 *
 * Results:
 *      NS_OK or NS_ERROR when duplicates are found,
 *
 * Side effects:
 *
 *      sockPtr->extractedHeaderFields is updated.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
CheckSingletonHeaderFields(Sock *sockPtr)
{
    size_t        i, idx;
    Ns_Set       *headers = sockPtr->reqPtr->headers;
    int           counts[Ns_NrElements(singletonRequestHeaderFields)] = {0};
    const char **singletonFields = sockPtr->extractedHeaderFields;

    memset(sockPtr->extractedHeaderFields, 0, sizeof(sockPtr->extractedHeaderFields));
    /*
     * Iterate just once over the host header fields. This is more efficient,
     * than for calling for all of these fields Ns_Set*Get functions, since
     * these iterate as well over the header fields.
     */
    for (idx = 0u; idx < headers->size; idx++) {
        const char *name       = headers->fields[idx].name;
        char        first_char = (CHARTYPE(lower, *name) != 0) ? *name : CHARCONV(lower, *name);

        for (i = 0; i < Ns_NrElements(singletonRequestHeaderFields); i++) {
            const char *singletonName = singletonRequestHeaderFields[i].name;
            int         cmp;

            /*
             * Call strcasecmp() only, when the first char is equal.
             */
            if (first_char != *singletonName) {
                continue;
            }
            cmp = strcasecmp(singletonName, name);
            //Ns_Log(Notice, "cmd %s vs %s -> %d",name, singletonName, cmp);

            if (cmp == 0) {
                if (++counts[i] > 1) {
                    sockPtr->reqPtr->parseError = singletonRequestHeaderFields[i].duplicateError;
                    return NS_ERROR;

                }
                if (singletonRequestHeaderFields[i].extract != NS_EXTRACTED_NONE) {
                    singletonFields[singletonRequestHeaderFields[i].extract] = headers->fields[idx].value;
                }
                break;
            } else if (cmp > 0) {
                /*
                 * The fields in singletonRequestHeaderFields are
                 * sorted. Later values can't match.
                 */
                break;
            }
        }
    }
    return NS_OK;
}


/*
 *----------------------------------------------------------------------
 *
 * SockSetServer --
 *
 *      Set virtual server from driver context or Host header.
 *
 * Results:
 *      void.
 *
 * Side effects:
 *
 *      Updates sockPtr->servPtr. In case an invalid server set, or the
 *      required host field in HTTP/1.1 is missing the HTTP-method is set to
 *      the constant "BAD".
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
SockSetServer(Sock *sockPtr)
{
    const char      *host = NULL;
    Request         *reqPtr;
    Driver          *drvPtr;
    const ServerMap *mapPtr = NULL;

    NS_NONNULL_ASSERT(sockPtr != NULL);

    reqPtr = sockPtr->reqPtr;
    assert(reqPtr != NULL);

    if (reqPtr->request.host != NULL && reqPtr->request.requestType == NS_REQUEST_TYPE_PLAIN) {
        /*
         * This is transitional code, for the case, we have missed something,
         * when, e.g., a vulnerability checker fires at us with invalid
         * requests.
         */
        Ns_Log(Notice, "REQPTR: SockSetServer reqPtr %p with host %p of sockPtr %p line '%s'"
               " (should not happen)",
               (void*)reqPtr,
               (const void*)reqPtr->request.host,
               (void*)sockPtr,
               reqPtr->request.line);
    }

    drvPtr = sockPtr->drvPtr;
    assert(drvPtr != NULL);

    sockPtr->servPtr  = drvPtr->servPtr;
    sockPtr->location = NULL;

    host = sockPtr->extractedHeaderFields[NS_EXTRACTED_HEADER_HOST];
    if (host == NULL && (reqPtr->request.version >= 1.1)) {
        /*
         * HTTP/1.1 requires host header
         */
        reqPtr->parseError = "request header field \"Host\" is missing in HTTP/1.1 request";
        goto bad_request;
    }

    if (host != NULL) {
        Tcl_DString hostDs;

        /*
         * DriverLookupHost() requires a writable string in the form of a
         * Tcl_DString.
         */
        Tcl_DStringInit(&hostDs);
        Tcl_DStringAppend(&hostDs, host, TCL_INDEX_NONE);
        mapPtr = DriverLookupHost(&hostDs, &sockPtr->reqPtr->request, drvPtr);
        Tcl_DStringFree(&hostDs);

        Ns_Log(DriverDebug, "SockSetServer: host '%s' request line '%s' servPtr %p",
               host, reqPtr->request.line, (void*)sockPtr->servPtr);
    } else {
        Ns_Log(DriverDebug, "SockSetServer: no host header field available, request line '%s' servPtr %p",
               reqPtr->request.line, (void*)sockPtr->servPtr);
    }

    if (mapPtr == NULL) {
        /*
         * If we have no mapPtr, fall back to the default server. This applies
         * the same way for global and per-server drivers.
         */
        mapPtr = drvPtr->defMapPtr;
        Ns_Log(DriverDebug, "SockSetServer: get default map entry %p", (const void*)mapPtr);
    }

    if (mapPtr != NULL) {
        /*
         * Get server and location from the configured mapping.
         */
        if (sockPtr->servPtr == NULL) {
            sockPtr->servPtr  = mapPtr->servPtr;
        }
        sockPtr->location = ns_strncopy(mapPtr->location, mapPtr->locationLength);
        Ns_Log(Debug, "SockSetServer: get location from mapping '%s'", sockPtr->location);
    } else {
        /*
         * There is no configured mapping.
         */
        if (sockPtr->servPtr == NULL) {
            reqPtr->parseError = "cannot determine server for request";
            goto bad_request;
        }
        /*
         * Could not lookup the virtual host, get the default location from
         * the driver or from local side of the socket connection.
         */
        Ns_Log(Notice, "SockSetServer: there is no predefined mapping for server '%s'", host);

        if (drvPtr->location != NULL) {
            sockPtr->location = ns_strncopy(drvPtr->location, drvPtr->locationLength);
            Ns_Log(Notice, "SockSetServer: there is no virtual host mapping for host '%s',"
                   "fall back to configured location '%s'",
                   host, drvPtr->location);
        } else {
            Tcl_DString    locationDs;
            const char    *hostName = NULL;
            unsigned short hostPort = 0;

            Tcl_DStringInit(&locationDs);

            if (reqPtr != NULL) {
                hostName = reqPtr->request.host;
                hostPort = reqPtr->request.port;
            }
            Ns_HttpLocationString(&locationDs,
                                  drvPtr->protocol,
                                  hostName != NULL ? hostName : Ns_SockGetAddr((Ns_Sock *)sockPtr),
                                  hostPort != 0 ? hostPort : Ns_SockGetPort((Ns_Sock *)sockPtr),
                                  drvPtr->defport);
            Ns_Log(Notice, "SockSetServer: computed location string '%s' hostname '%s' reqPtr.host '%s'",
                   drvPtr->location, hostName == NULL ? "NULL" : hostName,
                   reqPtr != NULL ? "NULL" : reqPtr->request.host);
            sockPtr->location = ns_strncopy(locationDs.string, locationDs.length);
            if (hostName != NULL && sockPtr->servPtr != NULL) {
                Ns_Log(Notice, "SockSetServer: serving request to server '%s'"
                       " with untrusted location '%s'",
                       sockPtr->servPtr->server, sockPtr->location);
                if (drvPtr->server != NULL) {
                    /*
                     * Per-server network driver
                     */
                    Ns_Log(Notice, "... consider loading driver %s globally in section"
                           "'ns/modules' and add 'ns_param %s %s' to section 'ns/module/%s/servers'",
                           drvPtr->moduleName, drvPtr->server, hostName, /*hostPort,*/ drvPtr->moduleName);
                } else {
                    /*
                     * Global network driver
                     */
                    Ns_Log(Notice, "... consider adding 'ns_param %s %s' to section 'ns/module/%s/servers'",
                           sockPtr->servPtr->server, hostName, /*hostPort,*/ drvPtr->moduleName);
                }
            }
        }

        Ns_Log(DriverDebug, "SockSetServer: get location from driver '%s'", sockPtr->location);
    }

    /*
     * Since the URLencoding can be set per server, we need the server
     * assignment to check the validity of the request URL.
     *
     * In some error conditions (e.g. from nssmtpd) the reqPtr->request.*
     * members might be NULL.
     */
    if (likely(sockPtr->servPtr != NULL)
        && NsEncodingIsUtf8(sockPtr->servPtr->encoding.urlEncoding)
        && reqPtr->request.url != NULL
        ) {
        if (!Ns_Valid_UTF8((const unsigned char *)reqPtr->request.url,
                           strlen(reqPtr->request.url), NULL)) {
            reqPtr->parseError = "Invalid UTF-8 encoding in url";
            goto bad_request;
        }
    }

    Ns_Log(DriverDebug, "SockSetServer host '%s' request line '%s' final location '%s'",
           host, reqPtr->request.line, sockPtr->location);
    return NS_OK;

 bad_request:
    Ns_Log(DriverDebug, "SockSetServer sets method to BAD");
    ns_free_const(reqPtr->request.method);
    reqPtr->request.method = ns_strdup("BAD");
    return NS_ERROR;
}

/*
 *======================================================================
 *  Spooler Thread: Receive asynchronously from the client socket
 *======================================================================
 */

/*
 *----------------------------------------------------------------------
 *
 * SpoolerThread --
 *
 *      Spooling socket driver thread.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Connections are accepted on the configured listen sockets,
 *      placed on the run queue to be serviced, and gracefully
 *      closed when done.  Async sockets have the entire request read
 *      here before queuing as well.
 *
 *----------------------------------------------------------------------
 */
static void
SpoolerThread(void *arg)
{
    SpoolerQueue  *queuePtr = (SpoolerQueue*)arg;
    char           charBuffer[1];
    int            pollTimeout;
    bool           stopping = NS_FALSE;
    Sock          *sockPtr, *nextPtr, *waitPtr = NULL, *readPtr = NULL;
    Ns_Time        now, diff;
    Driver        *drvPtr;
    PollData       pdata;

    Ns_ThreadSetName("-spooler:%s:%d-", queuePtr->threadName, queuePtr->id);
    queuePtr->threadName = Ns_ThreadGetName();

    /*
     * Loop forever until signaled to shut down and all
     * connections are complete and gracefully closed.
     */

    Ns_Log(Notice, "spooler%d: accepting connections", queuePtr->id);

    PollCreate(&pdata);
    Ns_GetTime(&now);

    while (!stopping) {

        /*
         * If there are any read sockets, set the bits
         * and determine the minimum relative timeout.
         */

        PollReset(&pdata);
        (void)PollSet(&pdata, queuePtr->pipe[0], (short)POLLIN, NULL);

        if (readPtr == NULL) {
            pollTimeout = 30 * 1000;
        } else {
            sockPtr = readPtr;
            while (sockPtr != NULL) {
                SockPoll(sockPtr, (short)POLLIN, &pdata);
                sockPtr = sockPtr->nextPtr;
            }
            pollTimeout = -1;
        }

        /*
         * Select and drain the trigger pipe if necessary.
         */

        /*
         * The driver trigger does not wake this spooler. Retry retained
         * uploads even if no more data or new uploads arrive.
         */
        if (waitPtr != NULL && (pollTimeout < 0 || pollTimeout > QUEUE_RETRY_MS)) {
            pollTimeout = QUEUE_RETRY_MS;
        }
        (void) PollWait(&pdata, pollTimeout);

        if (PollIn(&pdata, 0) && unlikely(ns_recv(queuePtr->pipe[0], charBuffer, 1u, 0) != 1)) {
            Ns_Fatal("spooler: trigger ns_recv() failed: %s",
                     ns_sockstrerror(ns_sockerrno));
        }

        /*
         * Attempt read-ahead of any new connections.
         */

        Ns_GetTime(&now);
        sockPtr = readPtr;
        readPtr = NULL;

        while (sockPtr != NULL) {
            nextPtr = sockPtr->nextPtr;
            drvPtr  = sockPtr->drvPtr;

            AtomicQueueStatsDecr(&drvPtr->spooler.stats.reading, "spooler reading");

            if (unlikely(PollHup(&pdata, sockPtr->pidx))) {
                /*
                 * Peer has closed the connection
                 */
                SockRelease(sockPtr, SOCK_CLOSE, 0);
                queuePtr->queuesize--;

            } else if (!PollIn(&pdata, sockPtr->pidx)) {
                /*
                 * Got no data
                 */
                if (Ns_DiffTime(&sockPtr->timeout, &now, &diff) <= 0) {
                    SockRelease(sockPtr, SOCK_READTIMEOUT, 0);
                    queuePtr->queuesize--;
                } else {
                    Push(sockPtr, readPtr);
                    (void)Ns_AtomicUint32FetchAddRelaxed(&drvPtr->spooler.stats.reading, 1u);
                }
            } else {
                /*
                 * Got some data
                 */
                SockState n = SockRead(sockPtr, 1, &now);
                switch (n) {
                case SOCK_MORE:
                    SockTimeout(sockPtr, &now, &drvPtr->recvwait);
                    Push(sockPtr, readPtr);
                    (void)Ns_AtomicUint32FetchAddRelaxed(&drvPtr->spooler.stats.reading, 1u);
                    break;

                case SOCK_READY:
                    assert(sockPtr->reqPtr != NULL);
                    Ns_Log(DriverDebug, "spooler thread done with request");
                    if (likely(SockSetServer(sockPtr) == NS_OK)) {
                        Push(sockPtr, waitPtr);
                        (void)Ns_AtomicUint32FetchAddRelaxed(&drvPtr->spooler.stats.waiting, 1u);
                    } else {
                        SockRelease(sockPtr, SOCK_BADHEADER, 0);
                        queuePtr->queuesize--;
                    }
                    break;

                case SOCK_BADHEADER:      NS_FALL_THROUGH; /* fall through */
                case SOCK_BADREQUEST:     NS_FALL_THROUGH; /* fall through */
                case SOCK_CLOSE:          NS_FALL_THROUGH; /* fall through */
                case SOCK_CLOSETIMEOUT:   NS_FALL_THROUGH; /* fall through */
                case SOCK_ENTITYTOOLARGE: NS_FALL_THROUGH; /* fall through */
                case SOCK_ERROR:          NS_FALL_THROUGH; /* fall through */
                case SOCK_READERROR:      NS_FALL_THROUGH; /* fall through */
                case SOCK_READTIMEOUT:    NS_FALL_THROUGH; /* fall through */
                case SOCK_SHUTERROR:      NS_FALL_THROUGH; /* fall through */
                case SOCK_SPOOL:          NS_FALL_THROUGH; /* fall through */
                case SOCK_TOOMANYHEADERS: NS_FALL_THROUGH; /* fall through */
                case SOCK_WRITEERROR:     NS_FALL_THROUGH; /* fall through */
                case SOCK_QUEUEFULL:      NS_FALL_THROUGH; /* fall through */
                case SOCK_WRITETIMEOUT:
                    SockRelease(sockPtr, n, errno);
                    queuePtr->queuesize--;
                    break;
                }
            }
            sockPtr = nextPtr;
        }

        /*
         * Attempt to queue any pending connection
         * after reversing the list to ensure oldest
         * connections are tried first.
         */

        if (waitPtr != NULL) {
            sockPtr = NULL;
            while ((nextPtr = waitPtr) != NULL) {
                Driver *sockDrvPtr = nextPtr->drvPtr;

                waitPtr = nextPtr->nextPtr;

                AtomicQueueStatsDecr(&sockDrvPtr->spooler.stats.waiting, "spooler waiting");

                Push(nextPtr, sockPtr);
            }
            while (sockPtr != NULL) {
                Driver        *sockDrvPtr = sockPtr->drvPtr;
                Ns_ReturnCode  queueStatus;

                nextPtr = sockPtr->nextPtr;
                queueStatus = NsQueueConn(sockPtr, &now);

                if (queueStatus == NS_TIMEOUT) {
                    Push(sockPtr, waitPtr);
                    (void)Ns_AtomicUint32FetchAddRelaxed(&sockDrvPtr->spooler.stats.waiting, 1u);

                } else {
                    if (queueStatus == NS_ERROR) {
                        SockRelease(sockPtr, SOCK_QUEUEFULL, 0);
                    }
                    queuePtr->queuesize--;
                }

                sockPtr = nextPtr;
            }
        }

        /*
         * Add more connections from the spooler queue
         */

        Ns_MutexLock(&queuePtr->lock);
        if (waitPtr == NULL) {
            sockPtr = (Sock*)queuePtr->sockPtr;
            queuePtr->sockPtr = NULL;
            while (sockPtr != NULL) {
                nextPtr = sockPtr->nextPtr;
                drvPtr  = sockPtr->drvPtr;

                AtomicQueueStatsDecr(&drvPtr->spooler.stats.queued, "spooler queued");

                SockTimeout(sockPtr, &now, &drvPtr->recvwait);
                Push(sockPtr, readPtr);
                (void)Ns_AtomicUint32FetchAddRelaxed(&drvPtr->spooler.stats.reading, 1u);

                queuePtr->queuesize++;
                sockPtr = nextPtr;
            }
        }

        /*
         * Check for shutdown
         */

        stopping = queuePtr->shutdown;
        Ns_MutexUnlock(&queuePtr->lock);
    }
    PollFree(&pdata);

    Ns_Log(Notice, "exiting");

    Ns_MutexLock(&queuePtr->lock);
    queuePtr->stopped = NS_TRUE;
    Ns_CondBroadcast(&queuePtr->cond);
    Ns_MutexUnlock(&queuePtr->lock);
}

static void
SpoolerQueueStart(SpoolerQueue *queuePtr, Ns_ThreadProc *proc)
{
    NS_NONNULL_ASSERT(proc != NULL);

    while (queuePtr != NULL) {
        if (ns_sockpair(queuePtr->pipe) != 0) {
            Ns_Fatal("ns_sockpair() failed: %s", ns_sockstrerror(ns_sockerrno));
        }
        Ns_ThreadCreate(proc, queuePtr, 0, &queuePtr->thread);
        queuePtr = queuePtr->nextPtr;
    }
}

static void
SpoolerQueueStop(SpoolerQueue *queuePtr, const Ns_Time *timeoutPtr, const char *name)
{

    NS_NONNULL_ASSERT(timeoutPtr != NULL);
    NS_NONNULL_ASSERT(name != NULL);

    while (queuePtr != NULL) {
        Ns_ReturnCode status;

        Ns_MutexLock(&queuePtr->lock);
        if (!queuePtr->stopped && !queuePtr->shutdown) {
            Ns_Log(Debug, "%s%d: triggering shutdown pipe %d", name, queuePtr->id, queuePtr->pipe[1]);
            queuePtr->shutdown = NS_TRUE;
            Ns_AtomicUint32StoreRelease(&queuePtr->wakePending, 1u);
            /*
             * In case queuePtr->pipe was not properly set up, the value of
             * pipe[1] will be zero. In such cases, not try to send data to
             * this pipe.
             */
            if (queuePtr->pipe[1] != 0) {
                Ns_Log(Debug, "%s%d: triggering shutdown Trigger pipe %d", name, queuePtr->id, queuePtr->pipe[1]);
                SockTrigger(queuePtr->pipe[1]);
            } else {
                queuePtr->stopped = NS_TRUE;
            }
        }
        status = NS_OK;
        while (!queuePtr->stopped && status == NS_OK) {
            status = Ns_CondTimedWait(&queuePtr->cond, &queuePtr->lock, timeoutPtr);
        }
        if (status != NS_OK) {
            Ns_Log(Warning, "%s%d: timeout waiting for shutdown", name, queuePtr->id);
        } else {
            /*Ns_Log(Notice, "%s%d: shutdown complete", name, queuePtr->id);*/
            if (queuePtr->thread != NULL) {
                Ns_ThreadJoin(&queuePtr->thread, NULL);
                queuePtr->thread = NULL;
            } else {
                Ns_Log(Notice, "%s%d: shutdown: thread already gone", name, queuePtr->id);
            }
            ns_sockclose(queuePtr->pipe[0]);
            ns_sockclose(queuePtr->pipe[1]);
        }
        Ns_MutexUnlock(&queuePtr->lock);
        queuePtr = queuePtr->nextPtr;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * SockSpoolerQueue --
 *
 *    Adds the specified socket to the spooler queue using a round-robin
 *    scheduling strategy across available spooler threads. This function
 *    locks the global spooler structure to select the next spooler thread,
 *    appends the socket to that thread's queue, and logs the operation.
 *    If the target spooler queue was previously empty, the function triggers
 *    the spooler thread to wake up and process the queued socket.
 *
 * Parameters:
 *    drvPtr  - Pointer to the Driver structure that holds the spooler thread list.
 *    sockPtr - Pointer to the Sock structure representing the socket to be queued.
 *
 * Results:
 *    None.
 *
 * Side Effects:
 *    - Updates the current spooler pointer in the Driver structure.
 *    - Modifies the spooler thread's queue by adding a new socket.
 *    - May trigger a spooler thread via SockTrigger() if the queue was empty.
 *
 *----------------------------------------------------------------------
 */
static void
SockSpoolerQueue(Driver *drvPtr, Sock *sockPtr)
{
    bool          trigger = NS_FALSE;
    SpoolerQueue *queuePtr;

    NS_NONNULL_ASSERT(drvPtr != NULL);
    NS_NONNULL_ASSERT(sockPtr != NULL);
    /*
     * Get the next spooler thread from the list; spooler requests are
     * distributed round-robin among all available spooler threads.
     */

    Ns_MutexLock(&drvPtr->spooler.lock);
    if (drvPtr->spooler.curPtr == NULL) {
        drvPtr->spooler.curPtr = drvPtr->spooler.firstPtr;
    }
    queuePtr = drvPtr->spooler.curPtr;
    drvPtr->spooler.curPtr = drvPtr->spooler.curPtr->nextPtr;
    Ns_MutexUnlock(&drvPtr->spooler.lock);

    Ns_Log(Debug, "Spooler: %d: started fd=%d: %" PRIdz " bytes",
           queuePtr->id, sockPtr->sock, sockPtr->reqPtr->length);

    Ns_MutexLock(&queuePtr->lock);
    if (queuePtr->sockPtr == NULL) {
        trigger = NS_TRUE;
    }
    Push(sockPtr, queuePtr->sockPtr);
    (void)Ns_AtomicUint32FetchAddRelaxed(&drvPtr->spooler.stats.queued, 1u);
    Ns_MutexUnlock(&queuePtr->lock);

    /*
     * Wake up spooler thread if the queue was empty.
     */

    if (trigger) {
        SockTrigger(queuePtr->pipe[1]);
    }
}

/*
 *======================================================================
 *  Writer Thread: Write asynchronously to the client socket
 *======================================================================
 */

/*
 *----------------------------------------------------------------------
 *
 * NsWriterLock, NsWriterUnlock --
 *
 *       Provide an API for locking and unlocking context information
 *       for streaming asynchronous writer jobs.  The locks are just
 *       needed for managing linkage between "connPtr" and a writer
 *       entry. The lock operations are rather infrequent and the
 *       lock duration is very short, such that at a single global
 *       appears sufficient.
 *
 * Results:
 *      None
 *
 * Side effects:
 *      Change Mutex state.
 *
 *----------------------------------------------------------------------
 */
void NsWriterLock(void) {
    Ns_MutexLock(&writerlock);
}

void NsWriterUnlock(void) {
    Ns_MutexUnlock(&writerlock);
}

/*
 *----------------------------------------------------------------------
 *
 * WriterSockFileVecCleanup --
 *
 *      Cleanup function for FileVec array in WriterSock structure.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Closing potentially file descriptors, freeing Ns_FileVec memory.
 *
 *----------------------------------------------------------------------
 */
static void
WriterSockFileVecCleanup(const WriterSock *wrSockPtr) {

    NS_NONNULL_ASSERT(wrSockPtr != NULL);

    if ( wrSockPtr->c.file.nbufs > 0) {
        TCL_SIZE_T i;

        Ns_Log(DriverDebug, "WriterSockRelease nbufs %" PRITcl_Size,
               wrSockPtr->c.file.nbufs);

        for (i = 0; i < wrSockPtr->c.file.nbufs; i++) {
            /*
             * The fd of c.file.currentbuf is always the same as
             * wrSockPtr->fd and therefore already closed at this point.
             */
            if ( (i != wrSockPtr->c.file.currentbuf)
                 && (wrSockPtr->c.file.bufs[i].fd != NS_INVALID_FD) ) {

                Ns_Log(DriverDebug, "WriterSockRelease must close fd %d",
                       wrSockPtr->c.file.bufs[i].fd);
                ns_close(wrSockPtr->c.file.bufs[i].fd);
            }
        }

        ns_free(wrSockPtr->c.file.bufs);
    }

    if (wrSockPtr->c.file.buf != NULL) {
        ns_free(wrSockPtr->c.file.buf);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * AtomicQueueStatsDecr --
 *
 *      Decrement a per-driver gauge shared by multiple queues.
 *      An unexpected zero is still reported and never wraps around.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Updates the gauge or logs a warning if it was already zero.
 *
 *----------------------------------------------------------------------
 */
static void
AtomicQueueStatsDecr(Ns_AtomicUint32 *counterPtr, const char *label)
{
    if (unlikely(!Ns_AtomicUint32DecrIfPositiveRelaxed(counterPtr))) {
        Ns_Log(Warning, "queue statistics inconsistency: %s counter is already zero", label);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * WriterSockRequire, WriterSockRelease --
 *
 *      Management functions for WriterSocks. WriterSockRequire() and
 *      WriterSockRelease() are responsible for obtaining and
 *      freeing "WriterSock" structures. When shuch a structure is finally
 *      released, it is removed from the queue, the socket is
 *      closed and the memory is freed.
 *
 * Results:
 *      WriterSockRequire() returns a WriterSock from a connection,
 *      the other functions return nothing.
 *
 * Side effects:
 *      Updating reference counters, closing socket, freeing memory.
 *
 *----------------------------------------------------------------------
 */
static WriterSock *
WriterSockRequire(const Conn *connPtr) {
    WriterSock *wrSockPtr;

    NS_NONNULL_ASSERT(connPtr != NULL);

    NsWriterLock();
    wrSockPtr = (WriterSock *)connPtr->strWriter;
    if (wrSockPtr != NULL) {
        wrSockPtr->refCount ++;
    }
    NsWriterUnlock();
    return wrSockPtr;
}

static void
WriterSockRelease(WriterSock *wrSockPtr) {
    SpoolerQueue *queuePtr;
    Sock         *sockPtr;

    NS_NONNULL_ASSERT(wrSockPtr != NULL);

    wrSockPtr->refCount --;

    Ns_Log(DriverDebug, "WriterSockRelease %p refCount %d keep %d",
           (void *)wrSockPtr, wrSockPtr->refCount, wrSockPtr->keep);

    if (wrSockPtr->refCount > 0) {
        return;
    }
    sockPtr = wrSockPtr->sockPtr;

    /*
     * A multiplexed driver may have a one-shot logical writability wakeup
     * armed for this writer queue.  Remove it before the writer job and its
     * wake argument cease to be valid.
     */
    if (sockPtr->drvPtr->sendCancelProc != NULL) {
        (*sockPtr->drvPtr->sendCancelProc)((Ns_Sock *)sockPtr,
                                           wrSockPtr->queuePtr);
    }

    Ns_Log(DriverDebug,
           "Writer: closed sock %d, file fd %d, error %d/%d, "
           "sent=%" TCL_LL_MODIFIER "d, flags=%X",
           sockPtr->sock, wrSockPtr->fd,
           wrSockPtr->status, wrSockPtr->err,
           wrSockPtr->nsent, wrSockPtr->flags);

    NsPoolAddBytesSent(wrSockPtr->poolPtr, wrSockPtr->nsent);

    if (wrSockPtr->doStream != NS_WRITER_STREAM_NONE) {
        Conn *connPtr;

        NsWriterLock();
        connPtr = wrSockPtr->connPtr;
        if (connPtr != NULL) {
            if (connPtr->strWriter == (NsWriterSock *)wrSockPtr) {
                connPtr->strWriter = NULL;
            }
            if (connPtr->sockPtr == wrSockPtr->sockPtr) {
                connPtr->sockPtr = NULL;
                connPtr->flags |= NS_CONN_CLOSED;
            }
        }
        NsWriterUnlock();

        /*
         * In case, writer streams are activated for this wrSockPtr, make sure
         * to release the temporary file. See thread Naviserver Open Files on the
         * sourceforge mailing list (starting July 2019).
         */
        if (wrSockPtr->doStream == NS_WRITER_STREAM_FINISH) {
            Ns_ReleaseTemp(wrSockPtr->fd);
        }
    }

    /*
     * Remove the entry from the queue and decrement counter
     */
    queuePtr = wrSockPtr->queuePtr;
    if (queuePtr->curPtr == wrSockPtr) {
        queuePtr->curPtr = wrSockPtr->nextPtr;
        queuePtr->queuesize--;
    } else {
        WriterSock *curPtr, *lastPtr = queuePtr->curPtr;

        for (curPtr = (lastPtr != NULL) ? lastPtr->nextPtr : NULL;
             curPtr != NULL;
             lastPtr = curPtr, curPtr = curPtr->nextPtr
             ) {
            if (curPtr == wrSockPtr) {
                lastPtr->nextPtr = wrSockPtr->nextPtr;
                queuePtr->queuesize--;
                break;
            }
        }
    }

    if ((wrSockPtr->err != 0) || (wrSockPtr->status != SPOOLER_OK)) {
        TCL_SIZE_T i;
        /*
         * Lookup the matching sockState from the spooler state. The array has
         * just 5 elements, on average, just 2 comparisons are needed (since
         * OK is at the end).
         */
        for (i = 0; i < Ns_NrElements(spoolerStateMap); i++) {
            if (spoolerStateMap[i].spoolerState == wrSockPtr->status) {
                SockError(sockPtr, spoolerStateMap[i].sockState, wrSockPtr->err);
                break;
            }
        }
        NsSockClose(sockPtr, (int)NS_FALSE);
    } else {
        NsSockClose(sockPtr, (int)wrSockPtr->keep);
    }
    ns_free(wrSockPtr->clientData);

    if (wrSockPtr->fd != NS_INVALID_FD) {
        if ((wrSockPtr->flags & NS_CONN_STREAM) != 0u) {
            Ns_MutexDestroy(&wrSockPtr->c.file.fdlock);
        }
        if (wrSockPtr->doStream != NS_WRITER_STREAM_FINISH) {
            (void) ns_close(wrSockPtr->fd);
        }
        WriterSockFileVecCleanup(wrSockPtr);

    } else if (wrSockPtr->c.mem.bufs != NULL) {
        if (wrSockPtr->c.mem.fmap.addr != NULL) {
            NsMemUmap(&wrSockPtr->c.mem.fmap);

        } else {
            int i;
            for (i = 0; i < wrSockPtr->c.mem.nbufs; i++) {
#ifdef WRITER_MEM_STATS
                if (i < wrSockPtr->headerbufs) {
                    WriterMemStatsIncr(&writerMemStats.counters.header_free);
                } else {
                    WriterMemStatsIncr(&writerMemStats.counters.mem_iov_frees);
                    WriterMemStatsAdd(
                                      &writerMemStats.counters.mem_iov_bytes_freed,
                                      wrSockPtr->c.mem.bufs[i].iov_len);
                }
#endif
                ns_free((char *)wrSockPtr->c.mem.bufs[i].iov_base);
            }
        }
        if (wrSockPtr->c.mem.bufs != wrSockPtr->c.mem.preallocated_bufs) {
            WriterMemStatsIncr(&writerMemStats.counters.mem_buf_array_free);
            ns_free(wrSockPtr->c.mem.bufs);
        }
    }

    if (wrSockPtr->headerString != NULL) {
        WriterMemStatsIncr(&writerMemStats.counters.header_free);
    }
    ns_free(wrSockPtr->headerString);

    WriterMemStatsIncr(&writerMemStats.counters.writersock_free);
    ns_free(wrSockPtr);
}


/*
 *----------------------------------------------------------------------
 *
 * WriterReadFromSpool --
 *
 *      Utility function of the WriterThread to read blocks from a
 *      file into the output buffer of the writer. It handles
 *      left overs from previous send attempts and takes care for
 *      locking in case simultaneous reading and writing from the
 *      same file.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Fills up curPtr->c.file.buf and updates counters/sizes.
 *
 *----------------------------------------------------------------------
 */
static SpoolerState
WriterReadFromSpool(WriterSock *curPtr) {
    NsWriterStreamState doStream;
    SpoolerState        status = SPOOLER_OK;
    size_t              maxsize, toRead;
    unsigned char      *bufPtr;

    NS_NONNULL_ASSERT(curPtr != NULL);

    doStream = curPtr->doStream;
    if (doStream != NS_WRITER_STREAM_NONE) {
        Ns_MutexLock(&curPtr->c.file.fdlock);
        toRead = curPtr->c.file.toRead;
        Ns_MutexUnlock(&curPtr->c.file.fdlock);
    } else {
        toRead = curPtr->c.file.toRead;

        Ns_Log(DriverDebug, "### WriterReadFromSpool [%" PRITcl_Size
               "]: fd %d tosend %lu files %" PRITcl_Size,
               curPtr->c.file.currentbuf, curPtr->fd, toRead, curPtr->c.file.nbufs);
    }

    maxsize = curPtr->c.file.maxsize;
    bufPtr  = curPtr->c.file.buf;

    /*
     * When bufsize > 0 we have a leftover from previous send. In such
     * cases, move the leftover to the front, and fill the reminder of
     * the buffer with new data from curPtr->c.
     */

    if (curPtr->c.file.bufsize > 0u) {
        Ns_Log(DriverDebug,
               "### WriterReadFromSpool %p %.6x leftover %" PRIdz " offset %ld",
               (void *)curPtr,
               curPtr->flags,
               curPtr->c.file.bufsize,
               (long)curPtr->c.file.bufoffset);
        if (likely(curPtr->c.file.bufoffset > 0)) {
            memmove(curPtr->c.file.buf,
                    curPtr->c.file.buf + curPtr->c.file.bufoffset,
                    curPtr->c.file.bufsize);
        }
        bufPtr = curPtr->c.file.buf + curPtr->c.file.bufsize;
        maxsize -= curPtr->c.file.bufsize;
    }
    if (toRead > maxsize) {
        toRead = maxsize;
    }

    /*
     * Read content from the file into the buffer.
     */
    if (toRead > 0u) {
        ssize_t n;

        if (doStream != NS_WRITER_STREAM_NONE) {
            /*
             * In streaming mode, the connection thread writes to the
             * spool file and the writer thread reads from the same
             * file.  Therefore, we have to re-adjust the current
             * read/writer position, which might be changed by the
             * other thread. These positions have to be locked, since
             * seeking might be subject to race conditions. Here we
             * set the read pointer to the position after the last
             * send operation.
             */
            Ns_MutexLock(&curPtr->c.file.fdlock);
            (void) ns_lseek(curPtr->fd, (off_t)curPtr->nsent, SEEK_SET);
        }

        if (curPtr->c.file.nbufs == 0) {
            /*
             * Working on a single fd.
             */
            n = ns_read(curPtr->fd, bufPtr, toRead);

        } else {
            /*
             * Working on an Ns_FileVec.
             */
            TCL_SIZE_T currentbuf = curPtr->c.file.currentbuf;
            size_t wantRead = curPtr->c.file.bufs[currentbuf].length;
            size_t segSize = (wantRead > toRead ? toRead : wantRead);

            n = ns_read(curPtr->fd, bufPtr, segSize);

            Ns_Log(DriverDebug, "### WriterReadFromSpool [%" PRITcl_Size
                   "] (nbufs %" PRITcl_Size
                   "): read from fd %d want %lu got %ld (remain %lu)",
                   currentbuf, curPtr->c.file.nbufs, curPtr->fd,  segSize, n, wantRead);

            if (n > 0) {
                /*
                 * Reduce the remaining length in the Ns_FileVec for the
                 * next iteration.
                 */
                curPtr->c.file.bufs[currentbuf].length -= (size_t)n;

                if ((size_t)n < wantRead) {
                    /*
                     * Partial read on a segment.
                     */
                    Ns_Log(DriverDebug, "### WriterReadFromSpool [%" PRITcl_Size
                           "] (nbufs %" PRITcl_Size
                           "): partial read on fd %d (got %ld)",
                           currentbuf, curPtr->c.file.nbufs,
                           curPtr->fd, n);

                } else if (currentbuf < curPtr->c.file.nbufs - 1 /* && (n == wantRead) */) {
                    /*
                     * All read from this segment, setup next read.
                     */
                    ns_close(curPtr->fd);
                    curPtr->c.file.bufs[currentbuf].fd = NS_INVALID_FD;

                    curPtr->c.file.currentbuf ++;
                    curPtr->fd = curPtr->c.file.bufs[curPtr->c.file.currentbuf].fd;

                    Ns_Log(DriverDebug, "### WriterReadFromSpool switch to [%" PRITcl_Size
                           "] fd %d",
                           curPtr->c.file.currentbuf, curPtr->fd);
                }
            }
        }

        if (n <= 0) {
            status = SPOOLER_READERROR;
        } else {
            /*
             * curPtr->c.file.toRead is still protected by
             * curPtr->c.file.fdlock when needed (in streaming mode).
             */
            curPtr->c.file.toRead -= (size_t)n;
            curPtr->c.file.bufsize += (size_t)n;
        }

        if (doStream != NS_WRITER_STREAM_NONE) {
            Ns_MutexUnlock(&curPtr->c.file.fdlock);
        }
    }

    return status;
}

/*
 *----------------------------------------------------------------------
 *
 * WriterSend --
 *
 *      Utility function of the WriterThread to send content to the client. It
 *      handles partial write operations from the lower level driver
 *      infrastructure.
 *
 * Results:
 *      either NS_OK or SOCK_ERROR;
 *
 * Side effects:
 *      Sends data, might reshuffle iovec.
 *
 *----------------------------------------------------------------------
 */
static SpoolerState
WriterSend(WriterSock *curPtr, int *err) {
    const struct iovec *bufs;
    struct iovec        vbuf;
    int                 nbufs;
    SpoolerState        status = SPOOLER_OK;
    size_t              toWrite;
    ssize_t             n;

    NS_NONNULL_ASSERT(curPtr != NULL);
    NS_NONNULL_ASSERT(err != NULL);

    /*
     * Prepare send operation
     */
    if (curPtr->fd != NS_INVALID_FD) {
        /*
         * We have a valid file descriptor, send data from file.
         *
         * Prepare sending a single buffer with curPtr->c.file.bufsize bytes
         * from the curPtr->c.file.buf to the client.
         */
        vbuf.iov_len = curPtr->c.file.bufsize;
        vbuf.iov_base = (void *)curPtr->c.file.buf;
        bufs = &vbuf;
        nbufs = 1;
        toWrite = curPtr->c.file.bufsize;
    } else {
        int i;

        /*
         * Prepare sending multiple memory buffers.  Get length of remaining
         * buffers.
         */
        toWrite = 0u;
        for (i = 0; i < curPtr->c.mem.nsbufs; i ++) {
            toWrite += curPtr->c.mem.sbufs[i].iov_len;
        }
        Ns_Log(DriverDebug,
               "### Writer wants to send remainder nbufs %d len %" PRIdz,
               curPtr->c.mem.nsbufs, toWrite);

        /*
         * Add buffers from the source and fill structure up to max
         */
        while (curPtr->c.mem.bufIdx  < curPtr->c.mem.nbufs &&
               curPtr->c.mem.sbufIdx < UIO_SMALLIOV) {
            const struct iovec *vPtr = &curPtr->c.mem.bufs[curPtr->c.mem.bufIdx];

            if (vPtr->iov_len > 0u && vPtr->iov_base != NULL) {

                Ns_Log(DriverDebug,
                       "### Writer copies source %d to scratch %d len %" PRIiovlen,
                       curPtr->c.mem.bufIdx, curPtr->c.mem.sbufIdx, vPtr->iov_len);

                toWrite += Ns_SetVec(curPtr->c.mem.sbufs, curPtr->c.mem.sbufIdx++,
                                     vPtr->iov_base, vPtr->iov_len);
                curPtr->c.mem.nsbufs++;
            }
            curPtr->c.mem.bufIdx++;
        }

        bufs  = curPtr->c.mem.sbufs;
        nbufs = curPtr->c.mem.nsbufs;
        Ns_Log(DriverDebug, "### Writer wants to send %d bufs size %" PRIdz,
               nbufs, toWrite);
    }

    /*
     * Perform the actual send operation.
     */
    n = NsDriverSend(curPtr->sockPtr, bufs, nbufs, 0u);

    if (n == -1) {
        *err = ns_sockerrno;
        status = SPOOLER_WRITEERROR;
    } else {
        /*
         * We have sent zero or more bytes.
         */
        if (curPtr->doStream != NS_WRITER_STREAM_NONE) {
            Ns_MutexLock(&curPtr->c.file.fdlock);
            curPtr->size -= (size_t)n;
            Ns_MutexUnlock(&curPtr->c.file.fdlock);
        } else {
            curPtr->size -= (size_t)n;
        }
        curPtr->nsent += n;
        if (n > 0) {
            curPtr->sockPtr->timeout.sec = 0;
        }

        if (curPtr->fd != NS_INVALID_FD) {
            /*
             * File-descriptor based send operation. Reduce the (remaining)
             * buffer size the amount of data sent and adjust the buffer
             * offset. For partial send operations, this will lead to a
             * remaining buffer size > 0.
             */
            curPtr->c.file.bufsize -= (size_t)n;
            curPtr->c.file.bufoffset = (off_t)n;

        } else {
            assert(n >= 0);
            assert((size_t)n <= toWrite);

            if ((size_t)n < toWrite) {
                /*
                 * We have a partial transmit from the iovec structure. We have to
                 * compact it to fill content in the next round.
                 */
                curPtr->c.mem.sbufIdx = Ns_ResetVec(curPtr->c.mem.sbufs,
                                                    curPtr->c.mem.nsbufs,
                                                    (size_t)n);
                curPtr->c.mem.nsbufs -= curPtr->c.mem.sbufIdx;

                memmove(curPtr->c.mem.sbufs,
                        curPtr->c.mem.sbufs + curPtr->c.mem.sbufIdx,
                        sizeof(struct iovec) * (size_t)curPtr->c.mem.nsbufs);
            } else {
                /*
                 * The complete scratch iovec was transmitted. Drop it so the next
                 * iteration fills the scratch array from the remaining source buffers
                 * instead of resending the same iovecs.
                 */
                curPtr->c.mem.sbufIdx = 0;
                curPtr->c.mem.nsbufs = 0;
            }
        }
    }

    return status;
}

/*
 *----------------------------------------------------------------------
 *
 * WriterGetInfoPtr --
 *
 *      Helper function to obtain ConnPoolInfo structure for a WriterSock.
 *
 *      The connInfoPtr is allocated only once per pool and cached in the
 *      WriterSock. Only the first time, a writer thread "sees" a pool, it
 *      allocates the structure for it.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Can allocate memory
 *
 *----------------------------------------------------------------------
 */
static ConnPoolInfo *ConnPoolInfoNew(ConnPool *poolPtr)
{
    ConnPoolInfo *result = ns_malloc(sizeof(ConnPoolInfo));

    result->currentPoolRate = 0;
    result->threadSlot = NsPoolAllocateThreadSlot(poolPtr, Ns_ThreadId());

    return result;
}

static Ns_ReturnCode ConnPoolInfoFreeCB(void *hashValue, const void *UNUSED(ctx))
{
    ns_free(hashValue);
    return NS_OK;
}

static ConnPoolInfo *
WriterGetInfoPtr(WriterSock *curPtr, Tcl_HashTable *pools)
{
    NS_NONNULL_ASSERT(curPtr != NULL);
    NS_NONNULL_ASSERT(pools != NULL);

    if (curPtr->infoPtr == NULL) {
        int            isNew;
        Tcl_HashEntry  *hPtr;

        hPtr = Tcl_CreateHashEntry(pools, (void*)curPtr->poolPtr, &isNew);
        if (isNew == 1) {
            /*
             * This is a pool that we have not seen yet.
             */
            curPtr->infoPtr = ConnPoolInfoNew(curPtr->poolPtr);
            Tcl_SetHashValue(hPtr, curPtr->infoPtr);
            Ns_Log(DriverDebug, "poollimit: pool '%s' allocate infoPtr with slot %lu poolLimit %d",
                   curPtr->poolPtr->pool,
                   curPtr->infoPtr->threadSlot,
                   curPtr->poolPtr->rate.poolLimit);
        } else {
            curPtr->infoPtr = (ConnPoolInfo *)Tcl_GetHashValue(hPtr);
        }
    }

    return curPtr->infoPtr;
}


/*
 *----------------------------------------------------------------------
 *
 * ConnPoolInfoResetRateCB --
 *
 *      Reset the currentPoolRate to zero for a new accumulation pass.
 *
 * Results:
 *      Always returns NS_OK.
 *
 * Side Effects:
 *      Sets infoPtr->currentPoolRate = 0.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
ConnPoolInfoResetRateCB(void *hashValue, const void *UNUSED(ctx))
{
    ((ConnPoolInfo *)hashValue)->currentPoolRate = 0;
    return NS_OK;
}


/*
 *----------------------------------------------------------------------
 *
 * ConnPoolInfoUpdateCB --
 *
 *      Called for each (ConnPool -> ConnPoolInfo) mapping to recalculate
 *      how much bandwidth the current writer thread should be allowed
 *      to use in this pool.
 *
 * Parameters:
 *      hashKey    - pointer to the ConnPool being updated.
 *      hashValue  - pointer to the ConnPoolInfo holding per-thread state.
 *      ctx        - unused.
 *
 * Results:
 *      Always returns NS_OK.
 *
 * Side Effects:
 *      - Computes totalPoolRate across all writer threads for this pool.
 *      - Determines threadDeltaRate (evenly splitting remaining capacity).
 *      - Sets infoPtr->deltaPercentage to one-tenth of that delta,
 *        clamped to not go below -50%.
 *      - Logs a Notice message if the pool is active.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
ConnPoolInfoUpdateCB(const void *hashKey, void *hashValue, const void *UNUSED(ctx))
{
    ConnPool     *poolPtr = ns_const2voidp(hashKey);
    ConnPoolInfo *infoPtr = hashValue;
    int           totalPoolRate, writerThreadCount, threadDeltaRate;

    /*
     * Compute the following indicators:
     *   - totalPoolRate: accumulated pool rates from all writer threads.
     *
     *   - threadDeltaRate: how much of the available bandwidth can i used
     *     the current thread. We assume that the distribution of writers
     *     between all writer threads is even, so we can split the
     *     available rate by the number of writer threads working on this
     *     pool.
     *
     *  - deltaPercentage: adjust in a single iteration just a fraction
     *    (e.g. 10 percent) of the potential change. This function is
     *    called often enough to justify delayed adjustments.
     */
    totalPoolRate = NsPoolTotalRate(poolPtr,
                                    infoPtr->threadSlot,
                                    infoPtr->currentPoolRate,
                                    &writerThreadCount);

    /*
     * If nothing is going on, allow a thread the full rate.
     */
    if (infoPtr->currentPoolRate == 0) {
        threadDeltaRate = (poolPtr->rate.poolLimit - totalPoolRate);
    } else {
        threadDeltaRate = (poolPtr->rate.poolLimit - totalPoolRate) / writerThreadCount;
    }
    infoPtr->deltaPercentage = threadDeltaRate / 10;
    if (infoPtr->deltaPercentage < -50) {
        infoPtr->deltaPercentage = -50;
    }

    if (totalPoolRate > 0) {
        Ns_Log(Notice, "... pool '%s' thread's pool rate %d total pool rate %d limit %d "
               "(#%d writer threads) -> computed rate %d (%d%%) ",
               NsPoolName(poolPtr->pool),
               infoPtr->currentPoolRate,
               totalPoolRate,
               poolPtr->rate.poolLimit,
               writerThreadCount,
               threadDeltaRate,
               infoPtr->deltaPercentage
               );
    }
    return NS_OK;
}

/*
 *----------------------------------------------------------------------
 *
 * WriterPerPoolRates --
 *
 *      Compute current bandwidths per pool and writer.
 *
 *      For a linked list of writer sockets in this thread, compute and update
 *      per-pool rate information:
 *        1. Reset each pool's accumulated rate.
 *        2. Walk the writer list, adding each writer's currentRate to its
 *           ConnPoolInfo.
 *        3. Invoke ConnPoolInfoUpdateCB on every pool so that deltaPercentage
 *           is recomputed based on global pool limits and thread counts.
 *
 * Parameters:
 *      writePtr   - first WriterSock in the thread's list of active writers.
 *      pools      - Tcl_HashTable mapping ConnPool* -> ConnPoolInfo*.
 *
 * Results:
 *      None.
 *
 * Side Effects:
 *      Updates the ConnPoolInfo entries in ‘pools' and emits log messages
 *      at DriverDebug and Notice levels.
 *
 *----------------------------------------------------------------------
 */
static void
WriterPerPoolRates(WriterSock *writePtr, Tcl_HashTable *pools)
{
    WriterSock     *curPtr;

    NS_NONNULL_ASSERT(writePtr != NULL);
    NS_NONNULL_ASSERT(pools != NULL);

    /*
     * Reset all pool rates.
     */
    NsForeachHashValue(pools, ConnPoolInfoResetRateCB, NULL);

    /*
     * Accumulate per-writer currentRate
     */
    for (curPtr = writePtr; curPtr != NULL; curPtr = curPtr->nextPtr) {
        /*
         * Does the writer come form a badwidth limited pool?
         */
        if (curPtr->poolPtr->rate.poolLimit > 0 && curPtr->currentRate > 0) {
            /*
             * Add the actual rate to the writer specific pool rate.
             */
            ConnPoolInfo *infoPtr = WriterGetInfoPtr(curPtr, pools);

            infoPtr->currentPoolRate += curPtr->currentRate;
            Ns_Log(DriverDebug, "poollimit pool '%s' added rate poolLimit %d poolRate %d",
                   curPtr->poolPtr->pool,
                   curPtr->poolPtr->rate.poolLimit,
                   infoPtr->currentPoolRate);
        }
    }

    /*
     * Recompute delta percentages using global writer counts.
     */
    NsForeachHashKeyValue(pools, ConnPoolInfoUpdateCB, NULL);
}

/*
 *----------------------------------------------------------------------
 *
 * BandwidthAdjustRateLimitsPerPool --
 *
 *      Recalculate per-pool bandwidth utilization and dynamically adjust
 *      each writer's rate limit based on pool-level deltas.  Writers that
 *      are currently transmitting above 90% of their individual limit will
 *      have their rateLimit increased or decreased proportionally to the
 *      pool's deltaPercentage, within the bounds of [5 KB/s, poolLimit].
 *      If global bandwidth management is disabled, this function is a no-op.
 *
 * Parameters:
 *      writers  - head of a linked list of WriterSock structures, one per
 *                 active writer connection.
 *      pools    - Tcl_HashTable mapping pool names to PoolRate statistics
 *                 (populated by WriterPerPoolRates).
 *
 * Returns:
 *      None.
 *
 * Side Effects:
 *      May modify the rateLimit field of WriterSock entries and emit notice-
 *      level logs via Ns_Log when a writer's limit is adjusted.
 *
 *----------------------------------------------------------------------
 */
static void
BandwidthAdjustRateLimitsPerPool(WriterSock *writers, Tcl_HashTable *pools)
{
    WriterSock *cur;

    if (Ns_AtomicUint32LoadAcquire(&NsWriterBandwidthManagement) == NS_FALSE) {
        return;
    }

    /* Recompute pool-level rate info */
    WriterPerPoolRates(writers, pools);

    /* Adjust individual writer rate limits based on pool deltas */
    for (cur = writers; cur != NULL; cur = cur->nextPtr) {
        ConnPoolInfo *info = cur->infoPtr;
        ConnPool     *pool = cur->poolPtr;
        bool          onLimit;
        int           newRate;

        if (cur->rateLimit <= 0
            || info == NULL
            || info->deltaPercentage == 0
            || pool->rate.poolLimit <= 0)
            {
                continue;
            }

        /* Only adjust busy writers near their limit */
        onLimit = (cur->currentRate * 100 / cur->rateLimit) > 90;
        if (!onLimit) {
            continue;
        }

        newRate = cur->currentRate +
            (cur->currentRate * info->deltaPercentage / 100);

        /* Clamp between minimum and pool limit */
        if (newRate > pool->rate.poolLimit) {
            newRate = pool->rate.poolLimit;
        } else if (newRate < 5) {
            newRate = 5;
        }

        if (newRate != cur->rateLimit) {
            Ns_Log(Notice,
                   "... pool '%s' rate limit changed from %d to %d KB/s (delta %d%%)",
                   pool->pool,
                   cur->rateLimit,
                   newRate,
                   info->deltaPercentage);
            cur->rateLimit = newRate;
        }
    }
}

/*
 *----------------------------------------------------------------------
 *
 * BandwidthComputeSleepTimeMs --
 *
 *      Determine how long (in milliseconds) a writer should sleep in order
 *      to adhere to its configured rateLimit.  The function compares the
 *      actual elapsed time implied by bytes sent at the currentRate against
 *      the target elapsed time implied by sending the same bytes at rateLimit.
 *      If the writer is ahead of schedule, it returns a positive delay
 *      (at least 1 ms) to throttle; otherwise returns 0.
 *
 * Parameters:
 *      w  - pointer to a WriterSock structure with fields:
 *             nsent       - total bytes sent so far
 *             currentRate - measured throughput (bytes per millisecond)
 *             rateLimit   - desired throughput limit (bytes per millisecond)
 *
 * Returns:
 *      The number of milliseconds the writer should pause before sending
 *      more data. Returns 0 if no sleep is needed or if any of nsent,
 *      currentRate, or rateLimit are non-positive.
 *
 * Side Effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
BandwidthComputeSleepTimeMs(const WriterSock *w)
{
    if (w->rateLimit <= 0 || w->nsent <= 0 || w->currentRate <= 0) {
        return 0;
    } else {
        int currentMs = (int)(w->nsent / (Tcl_WideInt)w->currentRate);
        int targetMs  = (int)(w->nsent / (Tcl_WideInt)w->rateLimit);
        return 1 + targetMs - currentMs;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * BandwidthAdjustPollForWriters --
 *
 *      Prepare the poll set for writer sockets and compute the
 *      appropriate timeout based on each writer's rate-limiting needs.
 *      Iterates through the linked list of WriterSock objects, determines
 *      how long each should sleep (via ComputeSleepTimeMs), and:
 *
 *        - If a writer still has data to send (size > 0) and no sleep is needed,
 *          adds its socket to the PollData for POLLOUT readiness and forces
 *          an immediate poll (timeout = -1).
 *        - If a writer must sleep before sending, adjusts the global timeout
 *          to the minimum remaining sleep interval.
 *        - If a writer is in STREAM_FINISH state with no remaining data,
 *          forces an immediate poll to finalize the stream.
 *
 * Returns:
 *      The timeout in milliseconds to use in the next PollWait call:
 *        - -1 to indicate an immediate poll (ready writers present or streams to finish)
 *        - A nonnegative value equal to the shortest required sleep interval
 *          among all writers, or the initial default (1000 ms) if no writers
 *          need throttling.
 *
 * Side Effects:
 *      Calls ComputeSleepTimeMs for each writer.
 *      May call SockPoll to register sockets for POLLOUT.
 *      Logs debug information about each writer's send rate and sleep time.
 *
 *----------------------------------------------------------------------
 */
static int
BandwidthAdjustPollForWriters(WriterSock *writers, PollData *pdata)
{
    int timeout = 1000;
    WriterSock *cur;

    for (cur = writers; cur != NULL; cur = cur->nextPtr) {
        int sleepMs = BandwidthComputeSleepTimeMs(cur);

        cur->sendReady      = NS_FALSE;
        cur->pollRegistered = NS_FALSE;

        Ns_Log(DriverDebug,
               "Writer(%p) sent=%" TCL_LL_MODIFIER "d curRate=%d limit=%d sleep=%d",
               (void*)cur,
               cur->nsent,
               cur->currentRate,
               cur->rateLimit,
               sleepMs);

        if (cur->size > 0) {
            if (sleepMs <= 0) {
                const Driver *drvPtr = cur->sockPtr->drvPtr;

                if (drvPtr->sendReadyProc != NULL) {
                    /*
                     * The callback atomically checks logical stream
                     * readiness and, when blocked, arms a one-shot wakeup
                     * for this writer queue.  Do not poll the transport fd:
                     * it may be shared by many logical streams.
                     */
                    cur->sendReady =
                        (*drvPtr->sendReadyProc)((Ns_Sock *)cur->sockPtr,
                                                 WriterSendWake,
                                                 cur->queuePtr);
                    if (cur->sendReady) {
                        timeout = 0;
                    }
                } else {
                    SockPoll(cur->sockPtr, POLLOUT, pdata);
                    cur->pollRegistered = NS_TRUE;
                    timeout = -1;
                }
            } else {
                timeout = MIN(sleepMs, timeout);
            }
        } else if (cur->doStream == NS_WRITER_STREAM_FINISH) {
            timeout = -1;
        }
    }

    return timeout;
}

/*
 *----------------------------------------------------------------------
 *
 * WriterSendWake --
 *
 *      Wake a writer or spooler thread waiting on its queue trigger.
 *      This function implements an Ns_DriverSendWakeProc callback passed
 *      to the logical-send readiness callbacks of network drivers using
 *      NS_DRIVER_VERSION_7 or newer.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Signals the write end of the queue's trigger pipe, causing the
 *      polling writer or spooler thread to wake.
 *
 *----------------------------------------------------------------------
 */
static void
WriterSendWake(void *arg)
{
    SpoolerQueue *queuePtr = arg;

    SockTrigger(queuePtr->pipe[1]);
}

/*
 *----------------------------------------------------------------------
 *
 * WriterThread --
 *
 *      Thread that writes files to clients.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Connections are accepted and their SockPtr is set to NULL
 *      such that closing actual connection does not close the socket.
 *
 *----------------------------------------------------------------------
 */
static void
WriterThread(void *arg)
{
    SpoolerQueue   *queuePtr = (SpoolerQueue*)arg;
    int             err, pollTimeout;
    bool            stopping = NS_FALSE;
    Ns_Time         now;
    Sock           *sockPtr;
    Driver         *drvPtr;
    WriterSock     *curPtr, *nextPtr, *writePtr = NULL;
    PollData        pdata;
    Tcl_HashTable   pools;     /* used for accumulating bandwidth per pool */

    Ns_ThreadSetName("-writer:%s:%d-", queuePtr->threadName, queuePtr->id);
    queuePtr->threadName = Ns_ThreadGetName();

    Tcl_InitHashTable(&pools, TCL_ONE_WORD_KEYS);

    /*
     * Loop forever until signaled to shut down and all
     * connections are complete and gracefully closed.
     */

    Ns_Log(Notice, "writer%d: accepting connections", queuePtr->id);
    PollCreate(&pdata);

    while (!stopping) {
        char charBuffer[1];

        /*
         * Prepare poll set
         */

        PollReset(&pdata);
        (void)PollSet(&pdata, queuePtr->pipe[0], (short)POLLIN, NULL);

        if (writePtr == NULL) {
            pollTimeout = 30 * 1000;
        } else {
            /* 1. adjust rate limits per pool */
            BandwidthAdjustRateLimitsPerPool(writePtr, &pools);
            /* 2. set up writer sockets in poll and get minimal timeout */
            pollTimeout = BandwidthAdjustPollForWriters(writePtr, &pdata);
        }

        Ns_Log(DriverDebug, "### Writer final pollTimeout %d", pollTimeout);

        /*
         * Select and drain the trigger pipe if necessary.
         */
        (void) PollWait(&pdata, pollTimeout);

        if (PollIn(&pdata, 0) && unlikely(ns_recv(queuePtr->pipe[0], charBuffer, 1u, 0) != 1)) {
            Ns_Fatal("writer: trigger ns_recv() failed: %s",
                     ns_sockstrerror(ns_sockerrno));
        }

        /*
         * Write to all available sockets
         */
        Ns_GetTime(&now);
        curPtr = writePtr;
        writePtr = NULL;

        while (curPtr != NULL) {
            NsWriterStreamState doStream;
            SpoolerState        spoolerState = SPOOLER_OK;
            bool attemptedWrite = NS_FALSE;
            bool logicalSendReady;

            nextPtr = curPtr->nextPtr;
            sockPtr = curPtr->sockPtr;
            drvPtr  = sockPtr->drvPtr;

            err = 0;

            /*
             * The truth value of doStream does not change through
             * concurrency.
             */
            doStream = curPtr->doStream;
            logicalSendReady = (drvPtr->sendReadyProc != NULL);

            if (curPtr->pollRegistered
                && unlikely(PollHup(&pdata, sockPtr->pidx))) {
                Ns_Log(DriverDebug, "### Writer %p reached POLLHUP fd %d", (void *)curPtr, sockPtr->sock);
                spoolerState = SPOOLER_CLOSE;
                err = 0;
                curPtr->infoPtr = WriterGetInfoPtr(curPtr, &pools);
                curPtr->infoPtr->currentPoolRate += curPtr->currentRate;


            } else if ((logicalSendReady && curPtr->sendReady)
                       || (curPtr->pollRegistered
                           && likely(PollOut(&pdata, sockPtr->pidx)))
                       || (doStream == NS_WRITER_STREAM_FINISH
                           && curPtr->size < 1u)) {

                /*
                 * The socket is writable, we can compute the rate, when
                 * something was sent already and some kind of rate limiting
                 * is in place ... and we have sent enough data to make a good
                 * estimate (just after the 2nd send, so more than driver
                 * buffer size.
                 */
                Ns_Log(DriverDebug, "Socket of pool '%s' is writable, writer limit %d nsent %ld",
                       curPtr->poolPtr->pool, curPtr->rateLimit, (long)curPtr->nsent);

                if (curPtr->rateLimit > 0
                    && (size_t)curPtr->nsent > curPtr->sockPtr->drvPtr->bufsize
                    )  {
                    Ns_Time diff;
                    time_t  currentMs;

                    Ns_DiffTime(&now, &curPtr->startTime, &diff);
                    currentMs = Ns_TimeToMilliseconds(&diff);
                    if (currentMs > 0) {
                        curPtr->currentRate = (int)((curPtr->nsent)/(Tcl_WideInt)currentMs);
                        Ns_Log(DriverDebug,
                               "Socket of pool '%s' is writable, currentMs %" PRId64
                               " has updated current rate %d",
                               curPtr->poolPtr->pool, (int64_t)currentMs, curPtr->currentRate);
                    }
                }
                Ns_Log(DriverDebug,
                       "### Writer %p can write to client fd %d (trigger %d) streaming %.6x"
                       " size %" PRIdz " nsent %" TCL_LL_MODIFIER "d bufsize %" PRIdz,
                       (void *)curPtr, sockPtr->sock, PollIn(&pdata, 0), doStream,
                       curPtr->size, curPtr->nsent, curPtr->c.file.bufsize);
                if (unlikely(curPtr->size < 1u)) {
                    /*
                     * Size < 1 means that everything was sent.
                     */
                    if (doStream != NS_WRITER_STREAM_ACTIVE) {
                        if (doStream == NS_WRITER_STREAM_FINISH) {
                            Ns_ReleaseTemp(curPtr->fd);
                        }
                        spoolerState = SPOOLER_CLOSE;
                    }
                } else {
                    /*
                     * If size > 0, there is still something to send.
                     * If we are spooling from a file, read some data
                     * from the (spool) file and place it into curPtr->c.file.buf.
                     */
                    if (curPtr->fd != NS_INVALID_FD) {
                        spoolerState = WriterReadFromSpool(curPtr);
                    }

                    if (spoolerState == SPOOLER_OK) {
                        attemptedWrite = NS_TRUE;
                        spoolerState = WriterSend(curPtr, &err);
                    }
                }
            } else {

                /*
                 *  Mark when first timeout occurred or check if it is already
                 *  for too long and we need to stop this socket
                 */
                if (sockPtr->timeout.sec == 0) {
                    Ns_Log(DriverDebug, "Writer %p fd %d setting sendwait " NS_TIME_FMT,
                           (void *)curPtr, sockPtr->sock,
                           (int64_t)curPtr->sockPtr->drvPtr->sendwait.sec,
                           curPtr->sockPtr->drvPtr->sendwait.usec);
                    SockTimeout(sockPtr, &now, &curPtr->sockPtr->drvPtr->sendwait);
                } else if (Ns_DiffTime(&sockPtr->timeout, &now, NULL) <= 0) {
                    //Ns_Log(DriverDebug, "Writer %p fd %d timeout", (void *)curPtr, sockPtr->sock);
                    Ns_Log(Warning,
                           "Writer %p fd %d timed out: sent %" TCL_LL_MODIFIER
                           "d, remaining %zu, logical driver %d",
                           (void *)curPtr,
                           sockPtr->sock,
                           curPtr->nsent,
                           curPtr->size,
                           drvPtr->sendReadyProc != NULL);
                    err = NS_ETIMEDOUT;
                    Ns_SockSetSendErrno((Ns_Sock *)sockPtr, (unsigned long)err);
                    spoolerState = SPOOLER_CLOSETIMEOUT;
                }
            }

            /*
             * Check result status and close the socket in case of
             * timeout or completion
             */
            WriterMemStatsIncr(&writerMemStats.counters.writer_queue_process_lock);
            Ns_MutexLock(&queuePtr->lock);
            if (spoolerState == SPOOLER_OK) {
                if (curPtr->size > 0u || doStream == NS_WRITER_STREAM_ACTIVE) {
                    WriterMemStatsIncr(&writerMemStats.counters.writer_process_keep);
                    if (attemptedWrite) {
                        WriterMemStatsIncr(&writerMemStats.counters.writer_process_keep_after_write);
                    } else {
                        WriterMemStatsIncr(&writerMemStats.counters.writer_process_keep_without_write);
                    }
                    Ns_Log(DriverDebug,
                           "Writer %p continue OK (size %" PRIdz ") => PUSH",
                           (void *)curPtr, curPtr->size);
                    Push(curPtr, writePtr);

                } else {
                    WriterMemStatsIncr(&writerMemStats.counters.writer_process_complete);

                    Ns_Log(DriverDebug,
                           "Writer %p done OK (size %" PRIdz ") => RELEASE",
                           (void *)curPtr, curPtr->size);
                    AtomicQueueStatsDecr(&drvPtr->writer.stats.writing, "writer writing");
                    WriterSockRelease(curPtr);
                }
            } else {
                /*
                 * spoolerState might be SPOOLER_CLOSE or SPOOLER_*TIMEOUT, or SPOOLER_*ERROR
                 */
                WriterMemStatsIncr(&writerMemStats.counters.writer_process_error);

                Ns_Log(DriverDebug,
                       "Writer %p fd %d release, not OK (status %d) => RELEASE",
                       (void *)curPtr, curPtr->sockPtr->sock, (int)spoolerState);
                curPtr->status = spoolerState;
                curPtr->err    = err;
                AtomicQueueStatsDecr(&drvPtr->writer.stats.writing, "writer writing");
                WriterSockRelease(curPtr);
            }
            Ns_MutexUnlock(&queuePtr->lock);
            curPtr = nextPtr;
        }

        /*
         * The pipe also signals streaming and rate-limit events.  Take
         * the queue lock only for pending submissions or shutdown.
         */
        if (Ns_AtomicUint32LoadAcquire(&queuePtr->wakePending) != 0u) {
            WriterMemStatsIncr(&writerMemStats.counters.writer_queue_adopt_lock);
            Ns_MutexLock(&queuePtr->lock);
            /*
             * Producers and shutdown set the hint under this same lock.
             * Clear it before unlocking so a later wakeup cannot be lost.
             */
            Ns_AtomicUint32StoreRelaxed(&queuePtr->wakePending, 0u);
            stopping = queuePtr->shutdown;
            if (queuePtr->sockPtr != NULL) {
                curPtr = queuePtr->sockPtr;
                queuePtr->sockPtr = NULL;
                while (curPtr != NULL) {
                    nextPtr = curPtr->nextPtr;
                    sockPtr = curPtr->sockPtr;
                    drvPtr  = sockPtr->drvPtr;

                    AtomicQueueStatsDecr(&drvPtr->writer.stats.queued, "writer queued");

                    SockTimeout(sockPtr, &now, &drvPtr->sendwait);
                    Push(curPtr, writePtr);
                    (void)Ns_AtomicUint32FetchAddRelaxed(&drvPtr->writer.stats.writing, 1u);

                    queuePtr->queuesize++;
                    curPtr = nextPtr;
                }
                queuePtr->curPtr = writePtr;
            }
            Ns_MutexUnlock(&queuePtr->lock);
        }
    }
    PollFree(&pdata);

    /*
     * Free ConnPoolInfo
     */
    NsForeachHashValue(&pools, ConnPoolInfoFreeCB, NULL);

    /*
     * Delete the hash table for pools.
     */
    Tcl_DeleteHashTable(&pools);

    Ns_Log(Notice, "exiting");

    Ns_MutexLock(&queuePtr->lock);
    queuePtr->stopped = NS_TRUE;
    Ns_CondBroadcast(&queuePtr->cond);
    Ns_MutexUnlock(&queuePtr->lock);
}

/*
 *----------------------------------------------------------------------
 *
 * NsWriterFinish --
 *
 *      Finish a streaming writer job (typically called at the close
 *      of a connection). A streaming writer job is fed typically by a
 *      sequence of ns_write operations. After such an operation, the
 *      WriterThread has to keep the writer job alive.
 *      NsWriterFinish() tells the WriterThread that no more
 *      other writer jobs will come from this connection.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Change the state of the writer job and trigger the queue.
 *
 *----------------------------------------------------------------------
 */
void
NsWriterFinish(NsWriterSock *wrSockPtr) {
    WriterSock *writerSockPtr = (WriterSock *)wrSockPtr;

    NS_NONNULL_ASSERT(wrSockPtr != NULL);

    Ns_Log(DriverDebug, "NsWriterFinish: %p", (void *)writerSockPtr);
    writerSockPtr->doStream = NS_WRITER_STREAM_FINISH;
    SockTrigger(writerSockPtr->queuePtr->pipe[1]);
}


/*
 *----------------------------------------------------------------------
 *
 * WriterSetupStreamingMode --
 *
 *      In streaming mode, setup a temporary fd which is used as input and
 *      output. Streaming i/o will append to the file, while the write will
 *      read from it.
 *
 * Results:
 *      Ns_ReturnCode (NS_OK, NS_ERROR, NS_FILTER_BREAK). In the last case
 *      signals that all processing was already performed and the caller can
 *      stop handling more data. On success, the function returns an fd as
 *      last argument.
 *
 * Side effects:
 *      Potentially allocating temp file and updating connPtr members.
 *
 *----------------------------------------------------------------------
 */
Ns_ReturnCode
WriterSetupStreamingMode(Conn *connPtr, const struct iovec *bufs, int nbufs, int *fdPtr)
{
    bool           first;
    size_t         wrote = 0u;
    WriterSock    *wrSockPtr1;
    Ns_ReturnCode  status = NS_OK;

    NS_NONNULL_ASSERT(connPtr != NULL);
    NS_NONNULL_ASSERT(fdPtr != NULL);

    Ns_Log(DriverDebug, "NsWriterQueue: streaming writer job");

    if (connPtr->fd == 0) {
        /*
         * Create a new temporary spool file and provide the fd to the
         * connection thread via connPtr.
         */
        first = NS_TRUE;
        wrSockPtr1 = NULL;

        *fdPtr = Ns_GetTemp();
        connPtr->fd = *fdPtr;

        Ns_Log(DriverDebug, "NsWriterQueue: new temporary file has fd %d", *fdPtr);

    } else {
        /*
         * Reuse previously created spool file.
         */
        first = NS_FALSE;
        wrSockPtr1 = WriterSockRequire(connPtr);

        if (wrSockPtr1 == NULL) {
            Ns_Log(Notice,
                   "NsWriterQueue: writer job was already canceled (fd %d); maybe user dropped connection",
                   connPtr->fd);
            return NS_ERROR;

        } else {
            /*
             * lock only, when first == NS_FALSE.
             */
            Ns_MutexLock(&wrSockPtr1->c.file.fdlock);
            (void)ns_lseek(connPtr->fd, 0, SEEK_END);
        }
    }

    /*
     * For the time being, handle just "string data" in streaming
     * output (iovec bufs). Write the content to the spool file.
     */
    {
        int i;

        for (i = 0; i < nbufs; i++) {
            ssize_t j = ns_write(connPtr->fd, bufs[i].iov_base, bufs[i].iov_len);

            if (j > 0) {
                wrote += (size_t)j;
                Ns_Log(Debug, "NsWriterQueue: fd %d [%d] spooled %" PRIdz " of %" PRIiovlen " OK %d",
                       connPtr->fd, i, j, bufs[i].iov_len, (j == (ssize_t)bufs[i].iov_len));
            } else {
                Ns_Log(Warning, "NsWriterQueue: spool to fd %d write operation failed",
                       connPtr->fd);
            }
        }
    }

    if (first) {
        connPtr->nContentSent = wrote;
#ifndef _WIN32
        /*
         * sock_set_blocking can't be used under windows, since sockets
         * are under windows no file descriptors.
         */
        (void)ns_sock_set_blocking(connPtr->fd, NS_FALSE);
#endif
        /*
         * Fall through to register stream writer with temp file
         */
    } else {
        WriterSock *writerSockPtr;

        /*
         * This is a later streaming operation, where the writer job
         * (strWriter) was previously established.
         */
        assert(wrSockPtr1 != NULL);
        /*
         * Update the controlling variables (size and toread) in the connPtr,
         * and the length info for the access log, and trigger the writer to
         * notify it about the change.
         */

        writerSockPtr = (WriterSock *)connPtr->strWriter;
        writerSockPtr->size += wrote;
        writerSockPtr->c.file.toRead += wrote;
        Ns_MutexUnlock(&wrSockPtr1->c.file.fdlock);

        connPtr->nContentSent += wrote;
        if (likely(wrSockPtr1->queuePtr != NULL)) {
            SockTrigger(wrSockPtr1->queuePtr->pipe[1]);
        }
        WriterSockRelease(wrSockPtr1);
        status = NS_FILTER_BREAK;
    }

    return status;
}


/*
 *----------------------------------------------------------------------
 *
 * NsWriterQueue --
 *
 *      Submit a new job to the writer queue.
 *
 * Results:
 *
 *      NS_ERROR means that the Writer thread refuses to accept this
 *      job and that the client (the connection thread) has to handle
 *      this data.  NS_OK means that the Writer thread cares for
 *      transmitting the content to the client.
 *
 * Side effects:
 *      Potentially adding a job to the writer queue.
 *
 *----------------------------------------------------------------------
 */

Ns_ReturnCode
NsWriterQueue(Ns_Conn *conn, size_t nsend,
              Tcl_Channel chan, FILE *fp, int fd,
              struct iovec *bufs, int nbufs,
              const Ns_FileVec *filebufs, TCL_SIZE_T nfilebufs,
              bool everysize)
{
    Conn          *connPtr;
    WriterSock    *wrSockPtr;
    SpoolerQueue  *queuePtr;
    DrvWriter     *wrPtr;
    bool           trigger = NS_FALSE;
    size_t         headerSize;
    Ns_ReturnCode  status = NS_OK;
    Ns_FileVec    *fbufs = NULL;
    TCL_SIZE_T     nfbufs = 0;

    NS_NONNULL_ASSERT(conn != NULL);
    connPtr = (Conn *)conn;

    if (unlikely(connPtr->sockPtr == NULL)) {
        Ns_Log(Warning,
               "NsWriterQueue: called without sockPtr size %" PRIdz " bufs %d flags %.6x stream %.6x chan %p fd %d",
               nsend, nbufs, connPtr->flags, connPtr->flags & NS_CONN_STREAM,
               (void *)chan, fd);
        status = NS_ERROR;
        wrPtr = NULL;
    } else {

        wrPtr = &connPtr->sockPtr->drvPtr->writer;

        Ns_Log(DriverDebug,
               "NsWriterQueue: size %" PRIdz " bufs %p (%d) flags %.6x stream %.6x chan %p fd %d thread %d",
               nsend, (void *)bufs, nbufs, connPtr->flags, connPtr->flags & NS_CONN_STREAM,
               (void *)chan, fd, wrPtr->threads);

        if (unlikely(wrPtr->threads == 0)) {
            Ns_Log(DriverDebug, "NsWriterQueue: no writer threads configured");
            status = NS_ERROR;

        } else if (nsend < (size_t)wrPtr->writersize && !everysize && connPtr->fd == 0) {
            Ns_Log(DriverDebug, "NsWriterQueue: file is too small(%" PRIdz " < %" PRIdz ")",
                   nsend, wrPtr->writersize);
            status = NS_ERROR;
        }
    }
    if (status != NS_OK) {
        return status;
    }

    assert(wrPtr != NULL);

    /*
     * In streaming mode, setup a temporary fd which is used as input and
     * output. Streaming i/o will append to the file, while the write will
     * read from it.
     */
    if (((connPtr->flags & NS_CONN_STREAM) != 0u) || connPtr->fd > 0) {

        if (wrPtr->doStream == NS_WRITER_STREAM_NONE) {
            status = NS_ERROR;
        } else if (unlikely(fp != NULL || fd != NS_INVALID_FD)) {
            Ns_Log(DriverDebug, "NsWriterQueue: does not stream from this source via writer");
            status = NS_ERROR;
        } else {
            status = WriterSetupStreamingMode(connPtr, bufs, nbufs, &fd);
        }

        if (unlikely(status != NS_OK)) {
            if (status == NS_FILTER_BREAK) {
                status = NS_OK;
            }
            return status;
        }

        /*
         * As a result of successful WriterSetupStreamingMode(), we have fd
         * set.
         */
        assert(fd != NS_INVALID_FD);

    } else {
        if (fp != NULL) {
            /*
             * The client provided an open file pointer and closes it
             */
            fd = ns_dup(fileno(fp));
        } else if (fd != NS_INVALID_FD) {
            /*
             * The client provided an open file descriptor and closes it
             */
            fd = ns_dup(fd);
        } else if (chan != NULL) {
            ClientData clientData;
            /*
             * The client provided an open Tcl channel and closes it
             */
            if (Tcl_GetChannelHandle(chan, TCL_READABLE, &clientData) != TCL_OK) {
                return NS_ERROR;
            }
            fd = ns_dup(PTR2INT(clientData));
        } else if (filebufs != NULL && nfilebufs > 0) {
            /*
             * The client provided Ns_FileVec with open files. The client is
             * responsible for closing it, like in all other cases.
             */
            size_t i;

            /*
             * This is the only case, where fbufs will be != NULL,
             * i.e. keeping a duplicate of the passed-in Ns_FileVec structure
             * for which the client is responsible.
             */
            fbufs = (Ns_FileVec *)ns_calloc((size_t)nfilebufs, sizeof(Ns_FileVec));

            nfbufs = nfilebufs;

            for (i = 0u; i < (size_t)nfilebufs; i++) {
                fbufs[i].fd = ns_dup(filebufs[i].fd);
                fbufs[i].length = filebufs[i].length;
                fbufs[i].offset = filebufs[i].offset;
            }
            /*
             * Place the fd of the first Ns_FileVec to fd.
             */
            fd = fbufs[0].fd;

            Ns_Log(DriverDebug, "NsWriterQueue: filevec mode, take first fd %d tosend %lu", fd, nsend);
        }
    }

    Ns_Log(DriverDebug, "NsWriterQueue: writer threads %d nsend %" PRIdz " writersize %" PRIdz,
           wrPtr->threads, nsend, wrPtr->writersize);

    assert(connPtr->poolPtr != NULL);
    connPtr->poolPtr->stats.spool++;

    wrSockPtr = (WriterSock *)ns_calloc(1u, sizeof(WriterSock));
    WriterMemStatsIncr(&writerMemStats.counters.writersock_new);

    wrSockPtr->sockPtr = connPtr->sockPtr;
    wrSockPtr->poolPtr = connPtr->poolPtr;  /* just for being able to trace back the origin, e.g. list */
    wrSockPtr->sockPtr->timeout.sec = 0;
    wrSockPtr->flags = connPtr->flags;
    wrSockPtr->refCount = 1;

    /*
     * Take the rate limit from the connection.
     */
    wrSockPtr->rateLimit = connPtr->rateLimit;
    if (wrSockPtr->rateLimit == -1) {
        /*
         * The value was not specified via connection. Use either the pool
         * limit as a base for the computation or fall back to the driver
         * default value.
         */
        if (connPtr->poolPtr->rate.poolLimit > 0) {
            /*
             * Very optimistic start value, but values will float through via
             * bandwidth management.
             */
            wrSockPtr->rateLimit = connPtr->poolPtr->rate.poolLimit / 2;
        } else {
            wrSockPtr->rateLimit = wrPtr->rateLimit;
        }
    }
    Ns_Log(WriterDebug, "### Writer(%d): initial rate limit %d KB/s",
           wrSockPtr->sockPtr->sock, wrSockPtr->rateLimit);

    /*
     * Make sure we have proper content length header for
     * keep-alive/pipelining.
     */
    Ns_ConnSetLengthHeader(conn, nsend, (wrSockPtr->flags & NS_CONN_STREAM) != 0u);

    /*
     * Flush the headers
     */

    if ((conn->flags & NS_CONN_SENTHDRS) == 0u) {
        Tcl_DString    ds;

        Tcl_DStringInit(&ds);
        Ns_Log(DriverDebug, "### Writer(%d): add header", fd);
        conn->flags |= NS_CONN_SENTHDRS;

        (void)Ns_FinalizeResponseHeaders(conn, nsend, 0u, &ds, NULL);

        headerSize = (size_t)ds.length;
        if (headerSize > 0u) {
            wrSockPtr->headerString = ns_strdup(Tcl_DStringValue(&ds));
            WriterMemStatsIncr(&writerMemStats.counters.header_alloc);
        }
        Tcl_DStringFree(&ds);
    } else {
        headerSize = 0u;
    }

    if (fd != NS_INVALID_FD) {
        /* maybe add mmap support for files (fd != NS_INVALID_FD) */

        wrSockPtr->fd = fd;
        wrSockPtr->c.file.bufs = fbufs;
        wrSockPtr->c.file.nbufs = nfbufs;

        if ((wrSockPtr->flags & NS_CONN_STREAM) != 0u) {
            char fdString[TCL_INTEGER_SPACE];

            Ns_MutexInit(&wrSockPtr->c.file.fdlock);
            snprintf(fdString, sizeof(fdString), "%d", fd);
            Ns_MutexSetName2(&wrSockPtr->c.file.fdlock,
                             "ns:writerstream", fdString);
        }

        Ns_Log(DriverDebug, "### Writer(%d) tosend %" PRIdz
               " files %" PRITcl_Size
               " bufsize %" PRIdz,
               fd, nsend, nfbufs, wrPtr->bufsize);

        if (unlikely(headerSize >= wrPtr->bufsize)) {
            /*
             * We have a header which is larger than bufsize; place it
             * as "leftover" and use the headerString as buffer for file
             * reads (rather rare case)
             */
            wrSockPtr->c.file.buf = (unsigned char *)wrSockPtr->headerString;
            wrSockPtr->c.file.maxsize = headerSize;
            wrSockPtr->c.file.bufsize = headerSize;
            wrSockPtr->headerString = NULL;
        } else if (headerSize > 0u) {
            /*
             * We have a header that fits into the bufsize; place it
             * as "leftover" at the end of the buffer.
             */
            wrSockPtr->c.file.buf = ns_malloc(wrPtr->bufsize);
            memcpy(wrSockPtr->c.file.buf, wrSockPtr->headerString, headerSize);
            wrSockPtr->c.file.bufsize = headerSize;
            wrSockPtr->c.file.maxsize = wrPtr->bufsize;

            WriterMemStatsIncr( &writerMemStats.counters.header_free);
            ns_free(wrSockPtr->headerString);

            wrSockPtr->headerString = NULL;
        } else {
            assert(wrSockPtr->headerString == NULL);
            wrSockPtr->c.file.buf = ns_malloc(wrPtr->bufsize);
            wrSockPtr->c.file.maxsize = wrPtr->bufsize;
        }
        wrSockPtr->c.file.bufoffset = 0;
        wrSockPtr->c.file.toRead = nsend;

    } else if (bufs != NULL) {
        int i, j, headerbufs = (headerSize > 0u ? 1 : 0);

#ifdef WRITER_MEM_STATS
        wrSockPtr->headerbufs = headerbufs;
#endif

        wrSockPtr->fd = NS_INVALID_FD;

        if (nbufs+headerbufs < UIO_SMALLIOV) {
            wrSockPtr->c.mem.bufs = wrSockPtr->c.mem.preallocated_bufs;
        } else {
            Ns_Log(DriverDebug, "NsWriterQueue: alloc %d iovecs", nbufs);
            wrSockPtr->c.mem.bufs = ns_calloc((size_t)nbufs + (size_t)headerbufs, sizeof(struct iovec));
            WriterMemStatsIncr(&writerMemStats.counters.mem_buf_array_alloc);
        }
        wrSockPtr->c.mem.nbufs = nbufs + headerbufs;

        if (headerbufs != 0) {
            wrSockPtr->c.mem.bufs[0].iov_base = wrSockPtr->headerString;
            wrSockPtr->c.mem.bufs[0].iov_len  = headerSize;
        }

        if (connPtr->fmap.addr != NULL) {
            Ns_Log(DriverDebug, "NsWriterQueue: deliver fmapped %p", (void *)connPtr->fmap.addr);
            /*
             * Deliver an mmapped file, no need to copy content
             *
             * The body iovecs point into the mapping and do not represent
             * separately allocated memory.
             */
            for (i = 0, j = headerbufs; i < nbufs; i++, j++) {
                wrSockPtr->c.mem.bufs[j].iov_base = bufs[i].iov_base;
                wrSockPtr->c.mem.bufs[j].iov_len  = bufs[i].iov_len;
            }
            /*
             * Transfer ownership of the mapping to the writer. The body iovecs
             * reference data inside the mapping and therefore are not released
             * individually. The separately allocated header remains owned by
             * headerString and is freed during WriterSock cleanup.
             */
            wrSockPtr->c.mem.fmap = connPtr->fmap;
            connPtr->fmap.addr = NULL;

        } else {
            /*
             * Deliver a content from iovec. The lifetime of the
             * source is unknown, we have to copy the content.
             *
             * In this branch, every c.mem.bufs[] payload is heap-owned and
             * will be released individually by WriterSockRelease().
             */
            for (i = 0, j = headerbufs; i < nbufs; i++, j++) {
                wrSockPtr->c.mem.bufs[j].iov_base = ns_malloc(bufs[i].iov_len);
                wrSockPtr->c.mem.bufs[j].iov_len  = bufs[i].iov_len;

                WriterMemStatsIncr(&writerMemStats.counters.mem_iov_allocs);
                WriterMemStatsAdd(&writerMemStats.counters.mem_iov_bytes_allocated, bufs[i].iov_len);

                memcpy(wrSockPtr->c.mem.bufs[j].iov_base, bufs[i].iov_base, bufs[i].iov_len);
            }
            /* The header is now owned by c.mem.bufs[0] */
            wrSockPtr->headerString = NULL;
        }

    } else {
        ns_free(wrSockPtr);
        return NS_ERROR;
    }

    /*
     * Add header size to total size.
     */
    nsend += headerSize;


    if (connPtr->clientData != NULL) {
        wrSockPtr->clientData = ns_strdup(connPtr->clientData);
    }
    wrSockPtr->startTime = *Ns_ConnStartTime(conn);

    /*
     * Setup streaming context before sending potentially headers.
     */

    if ((wrSockPtr->flags & NS_CONN_STREAM) != 0u) {
        wrSockPtr->doStream = NS_WRITER_STREAM_ACTIVE;
        assert(connPtr->strWriter == NULL);
        /*
         * Add a reference to the stream writer to the connection such
         * it can efficiently append to a stream when multiple output
         * operations happen. The backpointer (from the stream writer
         * to the connection is needed to clear the reference to the
         * writer in case the writer is deleted. No locks are needed,
         * since nobody can share this structure yet.
         */
        connPtr->strWriter = (NsWriterSock *)wrSockPtr;
        wrSockPtr->connPtr = connPtr;
    }


    /*
     * For drivers using delivery-lifetime tracking, writer processing
     * continues the ownership established when the request was dispatched.
     * Traditional TCP drivers use their existing socket lifecycle and do
     * not carry a delivery reference.
     */
    if ((wrSockPtr->sockPtr->flags & NS_CONN_DELIVERY_TRACKED) != 0u) {
        assert(NsSockDeliveryRefs((Ns_Sock *)wrSockPtr->sockPtr) > 0u);
    }

    connPtr->flags |= NS_CONN_SENT_VIA_WRITER;

    wrSockPtr->keep = (connPtr->keep > 0);
    wrSockPtr->size = nsend;
    Ns_Log(DriverDebug, "NsWriterQueue NS_CONN_SENT_VIA_WRITER connPtr %p",
           (void*)connPtr);

    if ((wrSockPtr->flags & NS_CONN_STREAM) == 0u) {
        Ns_Log(DriverDebug, "NsWriterQueue NS_CONN_SENT_VIA_WRITER connPtr %p clear sockPtr %p",
               (void*)connPtr, (void*)connPtr->sockPtr);
        connPtr->sockPtr = NULL;
        connPtr->flags |= NS_CONN_CLOSED;
        connPtr->nContentSent = nsend - headerSize;
    }

    /*
     * Get the next writer thread from the list, all writer requests are
     * rotated between all writer threads
     */

    Ns_MutexLock(&wrPtr->lock);
    if (wrPtr->curPtr == NULL) {
        wrPtr->curPtr = wrPtr->firstPtr;
    }
    queuePtr = wrPtr->curPtr;
    wrPtr->curPtr = wrPtr->curPtr->nextPtr;
    Ns_MutexUnlock(&wrPtr->lock);

    Ns_Log(WriterDebug, "Writer(%d): started: id=%d fd=%d, "
           "size=%" PRIdz ", flags=%X, rate %d KB/s: %s",
           wrSockPtr->sockPtr->sock,
           queuePtr->id, wrSockPtr->fd,
           nsend, wrSockPtr->flags,
           wrSockPtr->rateLimit,
           connPtr->request.line);

    /*
     * Now add new writer socket to the writer thread's queue
     */
    wrSockPtr->queuePtr = queuePtr;

    WriterMemStatsIncr(&writerMemStats.counters.writer_queue_submit_lock);
    Ns_MutexLock(&queuePtr->lock);
    trigger = (queuePtr->sockPtr == NULL);
    Push(wrSockPtr, queuePtr->sockPtr);
    if (trigger) {
        Ns_AtomicUint32StoreRelease(&queuePtr->wakePending, 1u);
    }
    (void)Ns_AtomicUint32FetchAddRelaxed(&wrSockPtr->sockPtr->drvPtr->writer.stats.queued, 1u);
    Ns_MutexUnlock(&queuePtr->lock);

    /*
     * Wake up writer thread
     */

    if (trigger) {
        SockTrigger(queuePtr->pipe[1]);
    }

    return NS_OK;
}

/*
 *----------------------------------------------------------------------
 *
 * DriverWriterFromObj --
 *
 *      Lookup driver by name and return its DrvWriter. When driverObj is
 *      NULL, get the driver from the conn.
 *
 * Results:
 *      Ns_ReturnCode
 *
 * Side effects:
 *      Set error message in interp in case of failure.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
DriverWriterFromObj(Tcl_Interp *interp, Tcl_Obj *driverObj, const Ns_Conn *conn, DrvWriter **wrPtrPtr) {
    Driver       *drvPtr;
    const char   *driverName = NULL;
    TCL_SIZE_T    driverNameLen = 0;
    DrvWriter    *wrPtr = NULL;
    Ns_ReturnCode result;

    /*
     * If no driver is provided, take the current driver. The caller has
     * to make sure that in cases, where no driver is specified, the
     * command is run in a connection thread.
     */
    if (driverObj == NULL) {
        if (conn != NULL) {
            driverName = Ns_ConnDriverName(conn);
            driverNameLen = (TCL_SIZE_T)strlen(driverName);
        }
    } else {
        driverName = Tcl_GetStringFromObj(driverObj, &driverNameLen);
    }

    if (driverName != NULL) {

        for (drvPtr = firstDrvPtr; drvPtr != NULL; drvPtr = drvPtr->nextPtr) {
            if (strncmp(driverName, drvPtr->threadName, (size_t)driverNameLen) == 0) {
                if (drvPtr->writer.firstPtr != NULL) {
                    wrPtr = &drvPtr->writer;
                }
                break;
            }
        }
    }
    if (unlikely(wrPtr == NULL)) {
        Ns_TclPrintfResult(interp, "no writer configured for a driver with name %s",
                           driverName);
        result = NS_ERROR;
    } else {
        *wrPtrPtr = wrPtr;
        result = NS_OK;
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * WriterSubmitObjCmd - subcommand of NsTclWriterObjCmd --
 *
 *      Implements "ns_writer submit" command.
 *      Send the provided data to the client.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
WriterSubmitObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int               result = TCL_OK;
    Ns_Conn          *conn;
    Tcl_Obj          *dataObj;
    Ns_ObjvSpec       args[] = {
        {"data", Ns_ObjvObj,  &dataObj, NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (Ns_ParseObjv(NULL, args, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else if (NsConnRequire(interp, NS_CONN_REQUIRE_ALL, &conn, &result) == NS_OK) {
        TCL_SIZE_T     size;
        unsigned char *data = Tcl_GetByteArrayFromObj(dataObj, &size);

        if (data != NULL) {
            struct iovec  vbuf;
            Ns_ReturnCode status;

            vbuf.iov_base = (void *)data;
            vbuf.iov_len = (size_t)size;

            status = NsWriterQueue(conn, (size_t)size, NULL, NULL, NS_INVALID_FD,
                                   &vbuf, 1,  NULL, 0, NS_TRUE);
            Tcl_SetObjResult(interp, Tcl_NewBooleanObj(status == NS_OK ? 1 : 0));
        }
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * WriterCheckInputParams -
 *
 *      Helper command for WriterSubmitFileObjCmd and WriterSubmitFilesObjCmd
 *      to check validity of filename, offset and size.
 *
 * Results:
 *      Standard Tcl result. Returns on success also fd and nrbytes.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
WriterCheckInputParams(Tcl_Interp *interp, const char *filenameString,
                       size_t size, off_t offset,
                       int *fdPtr, size_t *nrbytesPtr)
{
    int         result = TCL_OK, fd;
    struct stat st;
    size_t      nrbytes = 0u;

    Ns_Log(DriverDebug, "WriterCheckInputParams %s offset %" PRId64 " size %" PRIuz,
           filenameString, (int64_t)offset, size);

    /*
     * Check the size of the opened file, which may differ from the file
     * previously at this pathname.
     */
    fd = ns_open(filenameString, O_RDONLY | O_CLOEXEC, 0);
    if (unlikely(fd == NS_INVALID_FD)) {
        if (errno == ENOENT || errno == ENOTDIR) {
            Ns_TclPrintfResult(interp, "file does not exist '%s'", filenameString);
        } else {
            Ns_TclPrintfResult(interp, "could not open file '%s'", filenameString);
        }
        return TCL_ERROR;
    }

    if (unlikely(fstat(fd, &st) != 0)) {
        Ns_TclPrintfResult(interp, "could not fstat '%s': %s",
                           filenameString, Tcl_PosixError(interp));
        result = TCL_ERROR;

    } else if (unlikely(offset > st.st_size) || offset < 0) {
        Ns_TclPrintfResult(interp, "offset must be a positive value less or equal filesize");
        result = TCL_ERROR;

    } else if (size > 0 && unlikely((uintmax_t)size > (uintmax_t)(st.st_size - offset))) {
        Ns_TclPrintfResult(interp, "offset + size must be less or equal filesize");
        result = TCL_ERROR;

    } else {
        nrbytes = size > 0 ? size : (size_t)(st.st_size - offset);
    }

    if (offset > 0 && result == TCL_OK) {
        if (ns_lseek(fd, offset, SEEK_SET) == -1) {
            Ns_TclPrintfResult(interp, "cannot seek to position %ld", (long)offset);
            result = TCL_ERROR;
        }
    }

    if (result == TCL_OK) {
        *fdPtr = fd;
        *nrbytesPtr = nrbytes;
    } else {
        ns_close(fd);
    }

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * WriterSubmitFileObjCmd - subcommand of NsTclWriterObjCmd --
 *
 *      Implements "ns_writer submitfile" command.
 *      Send the provided file to the client.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
WriterSubmitFileObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int         result = TCL_OK;
    Ns_Conn    *conn;
    char       *fileNameString;
    int         headers = 0;
    Tcl_WideInt offset = 0, size = 0;
    Ns_ObjvValueRange offsetRange = {0, LLONG_MAX};
    Ns_ObjvValueRange sizeRange = {1, LLONG_MAX};
    Ns_ObjvSpec lopts[] = {
        {"-headers",  Ns_ObjvBool,    &headers, INT2PTR(NS_TRUE)},
        {"-offset",   Ns_ObjvMemUnit, &offset,  &offsetRange},
        {"-size",     Ns_ObjvMemUnit, &size,    &sizeRange},
        {NULL, NULL, NULL, NULL}
    };
    Ns_ObjvSpec args[] = {
        {"filename",  Ns_ObjvString, &fileNameString, NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (unlikely(Ns_ParseObjv(lopts, args, interp, 2, objc, objv) != NS_OK)) {
        result = TCL_ERROR;

    } else if (NsConnRequire(interp, NS_CONN_REQUIRE_ALL, &conn, &result) != NS_OK) {
        /*
         * Might be a soft error
         */
    } else if (unlikely( Ns_ConnSockPtr(conn) == NULL )) {
        Ns_Log(Warning,
               "NsWriterQueue: called without valid sockPtr, maybe connection already closed");
        Ns_TclPrintfResult(interp, "0");
        result = TCL_OK;

    } else {
        size_t      nrbytes = 0u;
        int         fd = NS_INVALID_FD;

        result = WriterCheckInputParams(interp, fileNameString,
                                        (size_t)size, (off_t)offset,
                                        &fd, &nrbytes);

        if (likely(result == TCL_OK)) {
            Ns_ReturnCode status;

            /*
             *  The caller requested that we build required headers
             */

            if (headers != 0) {
                Ns_ConnSetTypeHeader(conn, Ns_GetMimeType(fileNameString));
            }
            status = NsWriterQueue(conn, nrbytes, NULL, NULL, fd, NULL, 0,  NULL, 0, NS_TRUE);
            Tcl_SetObjResult(interp, Tcl_NewBooleanObj(status == NS_OK ? 1 : 0));

            if (fd != NS_INVALID_FD) {
                (void) ns_close(fd);
            } else {
                Ns_Log(Warning, "WriterSubmitFileObjCmd called with invalid fd");
            }

        } else if (fd != NS_INVALID_FD) {
            (void) ns_close(fd);
        }
    }

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * WriterGetMemunitFromDict --
 *
 *      Helper function to obtain a memory unit from a dict structure,
 *      optionally checking the value range.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      On errors, an error message is left in the interpreter.
 *
 *----------------------------------------------------------------------
 */
static int
WriterGetMemunitFromDict(Tcl_Interp *interp, Tcl_Obj *dictObj, Tcl_Obj *keyObj,
                         const Ns_ObjvValueRange *rangePtr, Tcl_WideInt *valuePtr)
{
    Tcl_Obj *intObj = NULL;
    int      result;

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(dictObj != NULL);
    NS_NONNULL_ASSERT(keyObj != NULL);
    NS_NONNULL_ASSERT(valuePtr != NULL);

    result = Tcl_DictObjGet(interp, dictObj, keyObj, &intObj);
    if (result == TCL_OK && intObj != NULL) {
        result = Ns_TclGetMemUnitFromObj(interp, intObj, valuePtr);
        if (result == TCL_OK && rangePtr != NULL) {
            result = Ns_CheckWideRange(interp, Tcl_GetString(keyObj), rangePtr, *valuePtr);
        }
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * WriterSubmitFilesObjCmd - subcommand of NsTclWriterObjCmd --
 *
 *      Implements "ns_writer submitfiles" command.  Send the provided files
 *      to the client. "files" are provided as a list of dicts, where every
 *      dict must contain a "filename" element and can contain an "-offset"
 *      and/or a "-length" element.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
WriterSubmitFilesObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int         result = TCL_OK;
    Ns_Conn    *conn;
    int         headers = 0;
    TCL_SIZE_T  nrSpecDicts;
    Tcl_Obj    *filespecsObj = NULL, **specDictObjv;
    Ns_ObjvSpec lopts[] = {
        {"-headers",  Ns_ObjvBool, &headers, INT2PTR(NS_TRUE)},
        {NULL, NULL, NULL, NULL}
    };
    Ns_ObjvSpec args[] = {
        {"filespecs", Ns_ObjvObj, &filespecsObj, NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (unlikely(Ns_ParseObjv(lopts, args, interp, 2, objc, objv) != NS_OK)) {
        result = TCL_ERROR;

    } else if (NsConnRequire(interp, NS_CONN_REQUIRE_ALL, &conn, &result) != NS_OK) {
        /*
         * Might be a soft error.
         */
    } else if (unlikely( Ns_ConnSockPtr(conn) == NULL )) {
        Ns_Log(Warning,
               "NsWriterQueue: called without valid sockPtr, "
               "maybe connection already closed");
        Ns_TclPrintfResult(interp, "0");
        result = TCL_OK;

    } else if (Tcl_ListObjGetElements(interp, filespecsObj, &nrSpecDicts, &specDictObjv) != TCL_OK) {
        Ns_TclPrintfResult(interp, "not a valid list of file specs: '%s'", Tcl_GetString(filespecsObj));
        result = TCL_ERROR;

    } else if (nrSpecDicts == 0) {
        Ns_TclPrintfResult(interp, "The provided list has to contain at least one file spec");
        result = TCL_ERROR;

    } else {
        size_t      totalbytes = 0u, i;
        Tcl_Obj    *keys[3], *filenameObj = NULL;
        Ns_FileVec *filebufs;
        const char *firstFilenameString = NULL;
        Ns_ObjvValueRange offsetRange = {0, LLONG_MAX};
        Ns_ObjvValueRange sizeRange = {1, LLONG_MAX};

        filebufs = (Ns_FileVec *)ns_calloc((size_t)nrSpecDicts, sizeof(Ns_FileVec));
        keys[0] = NsAtomObj(NS_ATOM_filename);
        keys[1] = NsAtomObj(NS_ATOM_DASH_offset);
        keys[2] = NsAtomObj(NS_ATOM_DASH_size);

        Tcl_IncrRefCount(keys[0]);
        Tcl_IncrRefCount(keys[1]);
        Tcl_IncrRefCount(keys[2]);

        for (i = 0u; i < (size_t)nrSpecDicts; i++) {
            filebufs[i].fd = NS_INVALID_FD;
        }

        /*
         * Iterate over the list of dicts.
         */
        for (i = 0u; i < (size_t)nrSpecDicts; i++) {
            Tcl_WideInt offset = 0, size = 0;
            int         rc, fd = NS_INVALID_FD;
            const char *filenameString;
            size_t      nrbytes;

            /*
             * Get required "filename" element.
             */
            filenameObj = NULL;
            rc = Tcl_DictObjGet(interp, specDictObjv[i], keys[0], &filenameObj);
            if (rc != TCL_OK || filenameObj == NULL) {
                Ns_TclPrintfResult(interp, "missing filename in dict '%s'",
                                   Tcl_GetString(specDictObjv[i]));
                result = TCL_ERROR;
                break;
            }

            filenameString = Tcl_GetString(filenameObj);
            if (firstFilenameString == NULL) {
                firstFilenameString = filenameString;
            }

            /*
             * Get optional "-offset" and "-size" elements.
             */
            if (WriterGetMemunitFromDict(interp, specDictObjv[i], keys[1], &offsetRange, &offset) != TCL_OK) {
                result = TCL_ERROR;
                break;
            }
            if (WriterGetMemunitFromDict(interp, specDictObjv[i], keys[2], &sizeRange, &size) != TCL_OK) {
                result = TCL_ERROR;
                break;
            }

            /*
             * Check validity of the provided values
             */
            result = WriterCheckInputParams(interp, Tcl_GetString(filenameObj),
                                            (size_t)size, (off_t)offset,
                                            &fd, &nrbytes);
            if (result != TCL_OK) {
                break;
            }

            filebufs[i].fd = fd;
            filebufs[i].offset = (off_t)offset;
            filebufs[i].length = nrbytes;

            totalbytes = totalbytes + (size_t)nrbytes;
        }
        Tcl_DecrRefCount(keys[0]);
        Tcl_DecrRefCount(keys[1]);
        Tcl_DecrRefCount(keys[2]);

        /*
         * If everything is ok, submit the request to the writer queue.
         */
        if (result == TCL_OK) {
            Ns_ReturnCode status;

            if (headers != 0 && firstFilenameString != NULL) {
                Ns_ConnSetTypeHeader(conn, Ns_GetMimeType(firstFilenameString));
            }
            status = NsWriterQueue(conn, totalbytes, NULL, NULL, NS_INVALID_FD, NULL, 0,
                                   filebufs, nrSpecDicts, NS_TRUE);
            /*
             * Provide a soft error like for "ns_writer submitfile".
             */
            Tcl_SetObjResult(interp, Tcl_NewBooleanObj(status == NS_OK ? 1 : 0));
        }

        /*
         * The NsWriterQueue() API makes the usual duplicates of the file
         * descriptors and the Ns_FileVec structure, so we have to cleanup
         * here.
         */
        for (i = 0u; i < (size_t)nrSpecDicts; i++) {
            if (filebufs[i].fd != NS_INVALID_FD) {
                (void) ns_close(filebufs[i].fd);
            }
        }
        ns_free(filebufs);

    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * WriterListObjCmd - subcommand of NsTclWriterObjCmd --
 *
 *      Implements "ns_writer list" command.
 *      List the current writer jobs.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
WriterListObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int          result = TCL_OK;
    NsServer    *servPtr = NULL;
    Ns_ObjvSpec  lopts[] = {
        {"-server",  Ns_ObjvServer, &servPtr, NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (unlikely(Ns_ParseObjv(lopts, NULL, interp, 2, objc, objv) != NS_OK)) {
        result = TCL_ERROR;

    } else {
        Tcl_DString       ds, *dsPtr = &ds;
        const Driver     *drvPtr;
        SpoolerQueue     *queuePtr;

        Tcl_DStringInit(dsPtr);

        for (drvPtr = firstDrvPtr; drvPtr != NULL; drvPtr = drvPtr->nextPtr) {
            const DrvWriter *wrPtr;

            /*
             * If server was specified, list only results from this server.
             */
            if (servPtr != NULL && servPtr != drvPtr->servPtr) {
                continue;
            }

            wrPtr = &drvPtr->writer;
            queuePtr = wrPtr->firstPtr;
            while (queuePtr != NULL) {
                const WriterSock *wrSockPtr;

                Ns_MutexLock(&queuePtr->lock);
                wrSockPtr = queuePtr->curPtr;
                while (wrSockPtr != NULL) {
                    char         ipString[NS_IPADDR_SIZE];
                    struct Sock *sockPtr = wrSockPtr->sockPtr;

                    if (nsconf.reverseproxymode.enabled
                        && ((struct sockaddr *)&sockPtr->clientsa)->sa_family != 0) {
                        ns_inet_ntop((struct sockaddr *)&sockPtr->clientsa, ipString, sizeof(ipString));
                    } else {
                        ns_inet_ntop((struct sockaddr *)&sockPtr->sa, ipString, sizeof(ipString));
                    }

                    (void) Tcl_DStringAppend(dsPtr, "{", 1);
                    (void) Ns_DStringAppendTime(dsPtr, &wrSockPtr->startTime);
                    (void) Tcl_DStringAppend(dsPtr, " ", 1);
                    (void) Tcl_DStringAppend(dsPtr, queuePtr->threadName, TCL_INDEX_NONE);
                    (void) Tcl_DStringAppend(dsPtr, " ", 1);
                    (void) Tcl_DStringAppend(dsPtr, drvPtr->threadName, TCL_INDEX_NONE);
                    (void) Tcl_DStringAppend(dsPtr, " ", 1);
                    (void) Tcl_DStringAppend(dsPtr, NsPoolName(wrSockPtr->poolPtr->pool), TCL_INDEX_NONE);
                    (void) Tcl_DStringAppend(dsPtr, " ", 1);
                    (void) Tcl_DStringAppend(dsPtr, ipString, TCL_INDEX_NONE);
                    (void) Ns_DStringPrintf(dsPtr, " %d %" PRIdz " %" TCL_LL_MODIFIER "d %d %d ",
                                            wrSockPtr->fd,
                                            wrSockPtr->size,
                                            wrSockPtr->nsent,
                                            wrSockPtr->currentRate,
                                            wrSockPtr->rateLimit);
                    (void) Tcl_DStringAppendElement(dsPtr,
                                                   (wrSockPtr->clientData != NULL)
                                                   ? wrSockPtr->clientData
                                                   : NS_EMPTY_STRING);
                    (void) Tcl_DStringAppend(dsPtr, "} ", 2);
                    wrSockPtr = wrSockPtr->nextPtr;
                }
                Ns_MutexUnlock(&queuePtr->lock);
                queuePtr = queuePtr->nextPtr;
            }
        }
        Tcl_DStringResult(interp, &ds);
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * WriterSizeObjCmd - subcommand of NsTclWriterObjCmd --
 *
 *      Implements "ns_writer size" command.
 *      Sets or queries size limit for sending via writer.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
WriterSizeObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int               result = TCL_OK;
    Tcl_Obj          *driverObj = NULL;
    Ns_Conn          *conn = NULL;
    Tcl_WideInt       intValue = -1;
    Ns_ObjvValueRange range = {1024, INT_MAX};
    Ns_ObjvSpec   *opts, optsNew[] = {
        {"-driver", Ns_ObjvObj, &driverObj, NULL},
        {NULL, NULL, NULL, NULL}
    };
    Ns_ObjvSpec   *args, argsNew[] = {
        {"?size", Ns_ObjvMemUnit, &intValue, &range},
        {NULL, NULL, NULL, NULL}
    };
#ifdef NS_WITH_DEPRECATED
    const char   *firstArgString;
    Ns_ObjvSpec   argsLegacy[] = {
        {"driver", Ns_ObjvObj,     &driverObj, NULL},
        {"?size", Ns_ObjvMemUnit, &intValue, &range},
        {NULL, NULL, NULL, NULL}
    };

    firstArgString = objc > 2 ? Tcl_GetString(objv[2]) : NULL;
    if (firstArgString != NULL) {
        if (*firstArgString != '-'
            && ((objc == 3 && CHARTYPE(digit, *firstArgString) == 0) ||
                objc == 4)) {
            args = argsLegacy;
            opts = NULL;
            Ns_LogDeprecated(objv, objc, "ns_writer size ?-driver /value/? ?/size/?", NULL);
        } else {
            args = argsNew;
            opts = optsNew;
        }
    } else {
        args = argsNew;
        opts = optsNew;
    }
#else
    args = argsNew;
    opts = optsNew;
#endif

    if (Ns_ParseObjv(opts, args, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else if ((driverObj == NULL)
               && NsConnRequire(interp, NS_CONN_REQUIRE_ALL, &conn, &result) != NS_OK) {
        /*
         * Might be a soft error.
         */
    } else {
        DrvWriter *wrPtr;

        if (DriverWriterFromObj(interp, driverObj, conn, &wrPtr) != NS_OK) {
            result = TCL_ERROR;

        } else if (intValue != -1) {
            /*
             * The optional argument was provided.
             */
            wrPtr->writersize = (size_t)intValue;
        }

        if (result == TCL_OK) {
            Tcl_SetObjResult(interp, Tcl_NewIntObj((int)wrPtr->writersize));
        }
    }

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * WriterStreamingObjCmd - subcommand of NsTclWriterObjCmd --
 *
 *      Implements "ns_writer streaming" command.
 *      Sets or queries streaming state of the writer.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
WriterStreamingObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp,
                      TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int          boolValue = -1, result = TCL_OK;
    Tcl_Obj     *driverObj = NULL;
    Ns_Conn     *conn = NULL;
    Ns_ObjvSpec *opts, optsNew[] = {
        {"-driver", Ns_ObjvObj, &driverObj, NULL},
        {NULL, NULL, NULL, NULL}
    };
    Ns_ObjvSpec *args, argsNew[] = {
        {"?value", Ns_ObjvBool, &boolValue, NULL},
        {NULL, NULL, NULL, NULL}
    };
#ifdef NS_WITH_DEPRECATED
    const char  *firstArgString;
    Ns_ObjvSpec  argsLegacy[] = {
        {"driver", Ns_ObjvObj,  &driverObj, NULL},
        {"?value", Ns_ObjvBool, &boolValue, NULL},
        {NULL, NULL, NULL, NULL}
    };

    firstArgString = objc > 2 ? Tcl_GetString(objv[2]) : NULL;
    if (firstArgString != NULL) {
        int argValue;
        if (*firstArgString != '-'
            && ((objc == 3 &&  Tcl_ExprBoolean(interp, firstArgString, &argValue) == TCL_OK) ||
                objc == 4)) {
            args = argsLegacy;
            opts = NULL;
            Ns_LogDeprecated(objv, objc, "ns_writer streaming ?-driver drv? ?/value/?", NULL);
        } else {
            args = argsNew;
            opts = optsNew;
        }
    } else {
        args = argsNew;
        opts = optsNew;
    }
#else
    args = argsNew;
    opts = optsNew;
#endif
    if (Ns_ParseObjv(opts, args, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else if ((driverObj == NULL)
               && NsConnRequire(interp, NS_CONN_REQUIRE_ALL, &conn, &result) != NS_OK) {
        /*
         * Might be a soft error.
         */

    } else {
        DrvWriter *wrPtr;

        if (DriverWriterFromObj(interp, driverObj, conn, &wrPtr) != NS_OK) {
            result = TCL_ERROR;

        } else if (boolValue != -1) {
            /*
             * The optional argument was provided.
             */
            wrPtr->doStream = (boolValue == 1 ? NS_WRITER_STREAM_ACTIVE : NS_WRITER_STREAM_NONE);
        }

        if (result == TCL_OK) {
            Tcl_SetObjResult(interp, Tcl_NewIntObj(wrPtr->doStream == NS_WRITER_STREAM_ACTIVE ? 1 : 0));
        }
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * NsTclWriterObjCmd --
 *
 *      Implements "ns_writer". This command is used for submitting data to
 *      the writer threads and to configure and query the state of the writer
 *      threads at run time.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
int
NsTclWriterObjCmd(ClientData clientData, Tcl_Interp *interp,
                  TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    const Ns_SubCmdSpec subcmds[] = {
        {"list",        WriterListObjCmd},
        {"size",        WriterSizeObjCmd},
        {"streaming",   WriterStreamingObjCmd},
        {"submit",      WriterSubmitObjCmd},
        {"submitfile",  WriterSubmitFileObjCmd},
        {"submitfiles", WriterSubmitFilesObjCmd},
        {NULL, NULL}
    };

    return Ns_SubcmdObjv(subcmds, clientData, interp, objc, objv);
}

/*======================================================================
 *  Async (log) writer: Write asynchronously to a disk
 *======================================================================
 */


/*
 *----------------------------------------------------------------------
 *
 * NsAsyncWriterQueueEnable --
 *
 *      Enable async writing and start the AsyncWriterThread if
 *      necessary
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Potentially starting a thread and set "stopped" to NS_FALSE.
 *
 *----------------------------------------------------------------------
 */
void
NsAsyncWriterQueueEnable(void)
{
    if (Ns_ConfigBool(NS_GLOBAL_CONFIG_PARAMETERS,
                      "asynclogwriter", NS_TRUE) == NS_TRUE) {
        AsyncWriter  *writerPtr = AsyncWriterGet();
        SpoolerQueue *queuePtr;

        if (writerPtr == NULL) {
            Ns_MutexLock(&reqLock);

            writerPtr = AsyncWriterGet();
            if (likely(writerPtr == NULL)) {
                /*
                 * Construct the writer privately.
                 */
                writerPtr = ns_calloc(1u, sizeof(AsyncWriter));
                Ns_MutexSetName2(&writerPtr->lock,
                                 "ns:driver", "async-writer");

                queuePtr = ns_calloc(1u, sizeof(SpoolerQueue));
                Ns_MutexSetName2(&queuePtr->lock,
                                 "ns:driver:async-writer", "queue");
                Ns_CondInit(&queuePtr->cond);

                writerPtr->firstPtr = queuePtr;
                writerPtr->drained = NS_TRUE;
                Ns_AtomicUint32Init(&writerPtr->drainRequested, 0u);
                Ns_AtomicUint64Init(&writerPtr->completed, 0u);
                writerPtr->batchsize = (size_t)Ns_ConfigMemUnitRange(
                    NS_GLOBAL_CONFIG_PARAMETERS, "asynclogwriterbatchsize",
                    "0", 0, 0, 16 * 1024 * 1024);
                Ns_ConfigTimeUnitRange(NS_GLOBAL_CONFIG_PARAMETERS,
                    "asynclogwriterflushinterval", "10ms",
                    0, 1000, 60, 0, &writerPtr->flushinterval);

                /*
                 * Create the trigger pipe before accepting submissions.
                 */
                if (ns_sockpair(queuePtr->pipe) != 0) {
                    Ns_Fatal("ns_sockpair() failed: %s",
                             ns_sockstrerror(ns_sockerrno));
                }

                /*
                 * Publish the initialized writer and queue.
                 * The pointer and readiness flag remain set until exit.
                 */
                asyncWriterProtected = writerPtr;
                Ns_AtomicUint32StoreRelease(&asyncWriterReady, 1u);

                /*
                 * Start after publication so the worker can obtain its
                 * context through AsyncWriterGet(). Earlier submissions
                 * remain queued, with their wakeup pending on the pipe.
                 *
                 * This process-wide writer is not joined by the driver queue
                 * shutdown code. Detach it so its thread resources are reclaimed
                 * on exit. Shutdown still waits for the bounded drain below.
                 */
                Ns_ThreadCreate(AsyncWriterThread, queuePtr, 0, NULL);
            }

            Ns_MutexUnlock(&reqLock);
        }

        assert(writerPtr != NULL);
        queuePtr = writerPtr->firstPtr;
        assert(queuePtr != NULL);

        Ns_MutexLock(&queuePtr->lock);
        /*
         * Prevent re-enable during shutdown.
         */
        if (writerPtr->pauses > 0u) {
            writerPtr->pauses--;
        }
        if (writerPtr->pauses == 0u && writerPtr->drained && !queuePtr->shutdown) {
            queuePtr->stopped = NS_FALSE;
        }
        Ns_MutexUnlock(&queuePtr->lock);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * NsAsyncWriterQueueDisable --
 *
 *      Stop accepting asynchronous write requests and wait up to the configured
 *      shutdown timeout for the consumer's drain acknowledgement. Temporary
 *      pauses are reference counted; each successful pause must be balanced by
 *      Enable(). Failure owns no pause and the caller must not close/reuse fd.
 *      Never hold a destination's producer mutex while waiting here.
 *
 *      When shutdown is NS_FALSE, the writer is disabled temporarily and
 *      may subsequently be re-enabled by NsAsyncWriterQueueEnable(). When
 *      shutdown is NS_TRUE, the shutdown is permanent and the writer thread
 *      is requested to exit.
 *
 *      The writer context is intentionally retained after permanent
 *      shutdown. Producers may already have observed the global writer
 *      pointer, and the writer thread may continue accessing its context
 *      briefly after reporting that the queue was drained. Late write
 *      requests therefore encounter a stopped queue and use the synchronous
 *      fallback safely.
 *
 *      Do not free asyncWriter or queuePtr, or close the queue's trigger
 *      descriptors here. Producers may already hold the queue pointer as a
 *      wake token. The writer context and trigger socket pair therefore have
 *      process lifetime. Late writes encounter a stopped queue and use the
 *      synchronous fallback; delayed wake operations remain harmless.
 *
 * Results:
 *      NS_OK after a drain acknowledgement, NS_ERROR on timeout. A failed
 *      temporary pause owns no reference; do not call Enable() for it.
 *
 * Side effects:
 *      Stops asynchronous queue admission, drains queued writes, and may
 *      request termination of the writer thread. A permanent shutdown cannot
 *      be reversed.
 *
 *----------------------------------------------------------------------
 */
Ns_ReturnCode
NsAsyncWriterQueueDisable(bool shutdown)
{
    AsyncWriter  *writerPtr = AsyncWriterGet();
    Ns_ReturnCode status = NS_OK;

    if (writerPtr != NULL) {
        SpoolerQueue *queuePtr = writerPtr->firstPtr;
        Ns_Time       timeout;
        bool          trigger = NS_FALSE;

        Ns_GetTime(&timeout);
        Ns_IncrTime(&timeout, nsconf.shutdowntimeout.sec, nsconf.shutdowntimeout.usec);
        Ns_MutexLock(&queuePtr->lock);

        if (!shutdown) {
            writerPtr->pauses++;
        }
        if (!queuePtr->stopped) {
            writerPtr->drained = NS_FALSE;
            queuePtr->stopped = NS_TRUE;
            trigger = NS_TRUE;
        }
        if (shutdown && !queuePtr->shutdown) {
            queuePtr->shutdown = NS_TRUE;
            trigger = NS_TRUE;
        }
        if (trigger) {
            Ns_AtomicUint32StoreRelease(&writerPtr->drainRequested, 1u);
            SockTrigger(queuePtr->pipe[1]);
        }
        /* Joining an existing shutdown must wait for its acknowledgement too.
         * A failed temporary pause owns no reference and MUST NOT close fd.
         */
        while (!writerPtr->drained) {
            if (Ns_CondTimedWait(&queuePtr->cond, &queuePtr->lock,
                                 &timeout) == NS_TIMEOUT && !writerPtr->drained) {
                status = NS_ERROR;
                if (!shutdown) {
                    writerPtr->pauses--;
                }
                break;
            }
        }
        Ns_MutexUnlock(&queuePtr->lock);
    }
    if (status != NS_OK) {
        errno = ETIMEDOUT;
    }
    return status;
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncWriteSynchronous --
 *
 *      Write the complete supplied buffer synchronously. Partial writes
 *      are retried, subject to a finite retry limit to avoid looping
 *      indefinitely when repeated write operations make no progress.
 *
 *      Write errors are reported directly to stderr. Using the normal
 *      logging facility here could recurse through the asynchronous log
 *      writer.
 *
 * Results:
 *      NS_OK when all requested bytes were written, otherwise NS_ERROR.
 *
 * Side effects:
 *      Writes to the supplied file descriptor and may write a diagnostic
 *      message to stderr.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
AsyncWriteSynchronous(int fd, const char *buffer, size_t nbyte)
{
    int retries = 100;

    while (nbyte > 0u) {
        ssize_t written = ns_write(fd, buffer, nbyte);

        if (unlikely(written < 0)) {
            if (errno == EINTR && retries-- > 0) {
                continue;
            }
            ns_fprintf(stderr, "error during async write (fd %d): %s\n",
                       fd, strerror(errno));
            return NS_ERROR;
        }
        if (written == 0) {
            if (retries-- <= 0) {
                WriteWarningRaw("no progress", fd, nbyte, written);
                return NS_ERROR;
            }
        } else {
            nbyte -= (size_t)written;
            buffer += written;
        }
    }
    return NS_OK;
}

/*
 *----------------------------------------------------------------------
 *
 * NsAsyncWritePrepare --
 *
 *      Allocate and initialize an asynchronous write request. The supplied
 *      data is copied into private storage so that the caller may release or
 *      reuse the original buffer immediately.
 *
 *      This function does not assign a file descriptor, inspect the writer
 *      state, enqueue the request, trigger the writer, or perform I/O.
 *
 * Results:
 *      Opaque pointer to a prepared asynchronous write request. The caller
 *      must transfer ownership to NsAsyncWriteSubmit().
 *
 * Side effects:
 *      Allocates memory and copies nbyte bytes from buffer.
 *
 *----------------------------------------------------------------------
 */
void *
NsAsyncWritePrepare(const char *buffer, size_t nbyte)
{
    AsyncWriteData *writePtr;

    NS_NONNULL_ASSERT(buffer != NULL);

    writePtr = ns_calloc(1u, sizeof(AsyncWriteData));
    writePtr->data = ns_malloc(nbyte + 1u);

    memcpy(writePtr->data, buffer, nbyte);
    writePtr->data[nbyte] = '\0';

    writePtr->fd      = NS_INVALID_FD;
    writePtr->bufsize = nbyte;

    return writePtr;
}

/*
 *----------------------------------------------------------------------
 *
 * NsAsyncWriteSubmit --
 *
 *      Assign a file descriptor to a prepared asynchronous write request
 *      and submit it to the writer queue.
 *
 *      Testing the stopped state and inserting the request are performed
 *      atomically under the queue lock. When the asynchronous writer is
 *      unavailable or stopped, the write is performed synchronously. A stopped
 *      writer must first complete older writes to the same descriptor; this exceptional
 *      fallback wait is bounded by the configured shutdown timeout. Timeout
 *      consumes the request and returns NS_ERROR without writing it.
 *
 *      Ownership of preparedPtr is consumed on every return path. On a
 *      successful enqueue, ownership passes to the writer. Otherwise, the
 *      request is released after the synchronous write or error handling.
 *
 * Results:
 *      NS_OK when the request was queued or written synchronously.
 *      NS_ERROR when the descriptor is invalid or the synchronous write
 *      could not write all data, including a timeout waiting for the drain.
 *
 * Side effects:
 *      May enqueue data or perform synchronous I/O. When the writer must be
 *      awakened, *wakeTokenPtr receives an opaque token for a subsequent
 *      call to NsAsyncWriteWake().
 *
 *----------------------------------------------------------------------
 */
Ns_ReturnCode
NsAsyncWriteSubmit(int fd, void *preparedPtr, void **wakeTokenPtr)
{
    AsyncWriteData *writePtr = preparedPtr;
    Ns_ReturnCode   status;

    NS_NONNULL_ASSERT(preparedPtr != NULL);
    NS_NONNULL_ASSERT(wakeTokenPtr != NULL);

    *wakeTokenPtr = NULL;

    if (fd < 0) {
        AsyncWriterRelease(writePtr);
        status  = NS_ERROR;

    } else {
        AsyncWriter  *writerPtr;

        writerPtr = AsyncWriterGet();
        /*
         * asyncWriter and its first queue have process lifetime once published.
         */
        if (writerPtr != NULL) {
            SpoolerQueue *queuePtr;
            bool          trigger;
            AsyncWriterFdCache *cachePtr = NULL;
            AsyncWriterFd *fdPtr = NULL, *candidate = NULL;
            uint64_t     *submittedPtr;
            bool          cacheMiss = NS_FALSE;

            /* Common log descriptors need one indexed store, with no TLS
             * lookup or allocation. Larger numbers retain sparse storage.
             * Only access the pointed-to position under the queue mutex.
             */
            if ((size_t)fd < sizeof(writerPtr->fdPositions) / sizeof(uint64_t)) {
                submittedPtr = &writerPtr->fdPositions[fd];
            } else {
                cachePtr = AsyncWriterFdCacheGet();
                fdPtr = AsyncWriterFdCacheFind(cachePtr, fd);
                cacheMiss = fdPtr == NULL;
                candidate = cacheMiss ? AsyncWriterFdNew(fd) : NULL;
                submittedPtr = fdPtr != NULL ? &fdPtr->submitted : NULL;
            }

            writePtr->fd = fd;
            queuePtr = writerPtr->firstPtr;
            assert(queuePtr != NULL);

            Ns_MutexLock(&queuePtr->lock);

            if (!queuePtr->stopped) {
                if (submittedPtr == NULL) {
                    fdPtr = AsyncWriterFdGet(writerPtr, fd, candidate);
                    submittedPtr = &fdPtr->submitted;
                }
                /* Reuse the existing queued count instead of maintaining
                 * another counter on every enqueue. The detached prefix
                 * and this queue's position together identify the request.
                 */
                *submittedPtr = writerPtr->dequeued + ++writerPtr->queued;
                trigger = queuePtr->sockPtr == NULL;

                writePtr->nextPtr = queuePtr->sockPtr;
                queuePtr->sockPtr = writePtr;

                if (trigger) {
                    /*
                     * queuePtr has process lifetime and can therefore serve as
                     * an opaque wake token.
                     */
                    *wakeTokenPtr = queuePtr;
                }

                Ns_MutexUnlock(&queuePtr->lock);
                if (cacheMiss) {
                    AsyncWriterFdCacheRemember(cachePtr, fdPtr, candidate);
                }
                return NS_OK;
            }

            /*
             * Only older writes to this descriptor constrain fallback order.
             * The single consumer completes a FIFO prefix and publishes its
             * position without taking the queue lock. Comparing this fd's
             * last submitted position with that prefix avoids per-fd atomics
             * and still releases an unrelated destination immediately.
             * Short timed waits avoid a lost notification: descriptor progress
             * can advance before the global drain's final broadcast, and a
             * later write to a different descriptor can still be blocked.
             */
            {
                uint64_t       target;
                Ns_Time        timeout = {0, 0};
                bool           haveTimeout = NS_FALSE;

                if (cacheMiss) {
                    fdPtr = AsyncWriterFdGet(writerPtr, fd, NULL);
                    submittedPtr = fdPtr != NULL ? &fdPtr->submitted : NULL;
                }
                target = submittedPtr != NULL ? *submittedPtr : 0u;

                while (Ns_AtomicUint64LoadAcquire(&writerPtr->completed) < target) {
                    Ns_Time now, wake;

                    Ns_GetTime(&now);
                    if (!haveTimeout) {
                        timeout = now;
                        Ns_IncrTime(&timeout, nsconf.shutdowntimeout.sec,
                                    nsconf.shutdowntimeout.usec);
                        haveTimeout = NS_TRUE;
                    }
                    if (Ns_DiffTime(&now, &timeout, NULL) >= 0) {
                        /* Completion may have advanced while this producer
                         * was descheduled between the predicate and clock.
                         */
                        if (Ns_AtomicUint64LoadAcquire(&writerPtr->completed) >= target) {
                            break;
                        }
                        Ns_MutexUnlock(&queuePtr->lock);
                        if (cacheMiss) {
                            AsyncWriterFdCacheRemember(cachePtr, fdPtr, candidate);
                        }
                        AsyncWriterRelease(writePtr);
                        ns_fprintf(stderr, "timeout waiting for async writer fd %d\n", fd);
                        errno = ETIMEDOUT;
                        return NS_ERROR;
                    }
                    wake = now;
                    Ns_IncrTime(&wake, 0, 10000);
                    if (Ns_DiffTime(&wake, &timeout, NULL) > 0) {
                        wake = timeout;
                    }
                    (void)Ns_CondTimedWait(&queuePtr->cond, &queuePtr->lock, &wake);
                }
            }
            Ns_MutexUnlock(&queuePtr->lock);
            if (cacheMiss) {
                AsyncWriterFdCacheRemember(cachePtr, fdPtr, candidate);
            }
        }

        /*
         * The writer is unavailable or stopped. The caller still holds any
         * lock needed to protect fd against closing or log rolling.
         */
        status = AsyncWriteSynchronous(fd, writePtr->data, writePtr->bufsize);
        AsyncWriterRelease(writePtr);
    }
    return status;
}


/*
 *----------------------------------------------------------------------
 *
 * NsAsyncWriteWake --
 *
 *      Wake the asynchronous writer after a request changed the queue
 *      from empty to nonempty. The wake token identifies the writer queue.
 *
 *      The queue and its trigger descriptors have process lifetime once
 *      published. A delayed wake racing with queue shutdown is therefore
 *      safe and may only cause a redundant trigger.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Writes to the asynchronous writer's trigger socket.
 *
 *----------------------------------------------------------------------
 */
void
NsAsyncWriteWake(void *wakeTokenPtr)
{
    SpoolerQueue *queuePtr = wakeTokenPtr;

    NS_NONNULL_ASSERT(wakeTokenPtr != NULL);

    SockTrigger(queuePtr->pipe[1]);
}



/*
 *----------------------------------------------------------------------
 *
 * NsAsyncWrite --
 *
 *      Write the supplied data via the asynchronous writer when it is
 *      available. When the request cannot be enqueued, perform the write
 *      synchronously in the calling thread.
 *
 *      A synchronous write failure is reported directly to stderr. Using
 *      the normal logging facility could recursively invoke this function
 *      and result in an infinite loop.
 *
 * Results:
 *      NS_OK when the request was accepted by the asynchronous writer or
 *      the synchronous fallback completed successfully. NS_ERROR when the
 *      synchronous fallback could not write all supplied data.
 *
 * Side effects:
 *      Queues an asynchronous write or performs synchronous I/O. Write
 *      failures may be reported directly to stderr.
 *
 *----------------------------------------------------------------------
 */
Ns_ReturnCode
NsAsyncWrite(int fd, const char *buffer, size_t nbyte)
{
    Ns_ReturnCode status;
    void         *preparedPtr;
    void         *wakeToken = NULL;

    NS_NONNULL_ASSERT(buffer != NULL);

    if (fd < 0) {
        return NS_ERROR;
    }

    /*
     * Avoid allocation and copying when no asynchronous writer was
     * configured. Once published, asyncWriter has process lifetime.
     */
    if (AsyncWriterGet() == NULL) {
        return AsyncWriteSynchronous(fd, buffer, nbyte);
    }

    preparedPtr = NsAsyncWritePrepare(buffer, nbyte);
    status = NsAsyncWriteSubmit(fd, preparedPtr, &wakeToken);

    if (wakeToken != NULL) {
        NsAsyncWriteWake(wakeToken);
    }

    return status;
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncWriterRelease --
 *
 *      Deallocate write data.
 *
 * Results:
 *      None
 *
 * Side effects:
 *      free memory
 *
 *----------------------------------------------------------------------
 */
static void
AsyncWriterRelease(AsyncWriteData *wdPtr)
{
    NS_NONNULL_ASSERT(wdPtr != NULL);

    ns_free(wdPtr->data);
    ns_free(wdPtr);
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncWriterInit --
 *
 *      Initialize the atomic readiness flag used to publish the async
 *      writer. Called once through NS_INIT_ONCE in AsyncWriterGet().
 *      Does not allocate the writer or start its thread.
 *
 * Results:
 *      NS_TRUE, as required by the NS_INIT_ONCE callback convention.
 *
 * Side effects:
 *      Initializes the readiness flag and any synchronization resources
 *      required by its atomic implementation, and allocates the descriptor
 *      cache TLS key with its thread-exit cleanup procedure.
 *
 *----------------------------------------------------------------------
 */
static bool
AsyncWriterInit(void)
{
    Ns_AtomicUint32Init(&asyncWriterReady, 0u);
    Ns_TlsAlloc(&asyncWriterFdTls, AsyncWriterFdCacheFree);

    return NS_TRUE;
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncWriterGet --
 *
 *      Obtain the published async writer. Initialize the readiness flag
 *      once, then read it with acquire semantics. Observing readiness
 *      makes the pointer and all initialization preceding its release
 *      publication visible to the calling thread.
 *
 *      The published pointer remains unchanged and its context remains
 *      allocated until process exit. A non-NULL result does not imply
 *      that the queue is accepting submissions; its stopped and shutdown
 *      state must be checked under the queue lock.
 *
 * Results:
 *      The published writer, or NULL if publication has not occurred.
 *
 * Side effects:
 *      May initialize the readiness flag on the first call.
 *
 *----------------------------------------------------------------------
 */
static AsyncWriter *
AsyncWriterGet(void)
{
    NS_INIT_ONCE(AsyncWriterInit);

    if (Ns_AtomicUint32LoadAcquire(&asyncWriterReady) == 0u) {
        return NULL;
    }

    return asyncWriterProtected;
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncWriterFdNew --
 *
 *      Prepare an unpublished descriptor entry before taking the queue lock.
 *
 * Results:
 *      A newly allocated entry with no submitted FIFO position.
 *
 * Side effects:
 *      Allocates memory outside the queue mutex.
 *
 *----------------------------------------------------------------------
 */
static AsyncWriterFd *
AsyncWriterFdNew(int fd)
{
    AsyncWriterFd *fdPtr = ns_calloc(1u, sizeof(AsyncWriterFd));

    fdPtr->fd = fd;
    return fdPtr;
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncWriterFdGet --
 *
 *      Find the process-lifetime entry under the existing queue mutex. If
 *      absent, register the caller's already initialized candidate, if any.
 *      Only cache misses enter this registry; the warm enqueue path uses a
 *      thread-private cache. No allocation or atomic initialization occurs
 *      while the queue mutex is held.
 *
 * Results:
 *      The registered entry, or NULL when absent without a candidate.
 *
 * Side effects:
 *      May register candidate and update the shared last-entry cache. The
 *      caller disposes of an unused candidate after releasing the mutex.
 *
 *----------------------------------------------------------------------
 */
static AsyncWriterFd *
AsyncWriterFdGet(AsyncWriter *writerPtr, int fd, AsyncWriterFd *candidate)
{
    AsyncWriterFd *fdPtr = writerPtr->cachedFdPtr;
    size_t        bucket = (unsigned int)fd % 64u;

    if (fdPtr == NULL || fdPtr->fd != fd) {
        for (fdPtr = writerPtr->fds[bucket]; fdPtr != NULL; fdPtr = fdPtr->nextPtr) {
            if (fdPtr->fd == fd) {
                break;
            }
        }
        if (fdPtr == NULL && candidate != NULL) {
            fdPtr = candidate;
            fdPtr->nextPtr = writerPtr->fds[bucket];
            writerPtr->fds[bucket] = fdPtr;
        }
        if (fdPtr != NULL) {
            writerPtr->cachedFdPtr = fdPtr;
        }
    }
    return fdPtr;
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncWriterFdCacheGet, AsyncWriterFdCacheFree --
 *
 *      Create/retrieve a thread-private descriptor cache, or release it at
 *      thread exit. Native TLS avoids a library lookup on cache hits and
 *      is cleared by the same cleanup callback. No pointer survives cleanup;
 *      late TLS-cleanup logging can safely create a fresh cache.
 *
 * Results:
 *      CacheGet returns the current thread's cache. CacheFree returns void.
 *
 * Side effects:
 *      Allocate or release cache storage outside the queue mutex. Descriptor
 *      entries are process-owned and are never freed by these functions.
 *
 *----------------------------------------------------------------------
 */
static AsyncWriterFdCache *
AsyncWriterFdCacheGet(void)
{
#if defined(NS_THREAD_LOCAL)
    AsyncWriterFdCache *cachePtr = asyncWriterFdCachePtr;
#else
    AsyncWriterFdCache *cachePtr = Ns_TlsGet(&asyncWriterFdTls);
#endif

    if (cachePtr == NULL) {
        cachePtr = ns_calloc(1u, sizeof(AsyncWriterFdCache));
        cachePtr->mask = 15u;
        cachePtr->entries = ns_calloc(cachePtr->mask + 1u, sizeof(AsyncWriterFd *));
        Ns_TlsSet(&asyncWriterFdTls, cachePtr);
#if defined(NS_THREAD_LOCAL)
        asyncWriterFdCachePtr = cachePtr;
#endif
    }
    return cachePtr;
}

static void
AsyncWriterFdCacheFree(void *arg)
{
    AsyncWriterFdCache *cachePtr = arg;

#if defined(NS_THREAD_LOCAL)
    if (asyncWriterFdCachePtr == cachePtr) {
        asyncWriterFdCachePtr = NULL;
    }
#endif
    ns_free(cachePtr->entries);
    ns_free(cachePtr);
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncWriterFdCacheFind, AsyncWriterFdCachePut --
 *
 *      Look up or insert an immutable descriptor entry in thread-private
 *      open-addressed storage. Grow before reaching half occupancy so warm
 *      lookups do not depend on the shared registry's bucket chains. Call
 *      only outside the queue mutex. Slots cache stable pointers across fd
 *      reuse; mutable sequence state remains protected by the queue mutex.
 *
 * Results:
 *      CacheFind returns the entry or NULL; CachePut returns void.
 *
 * Side effects:
 *      CachePut may grow and rehash the private table. No locks are acquired.
 *
 *----------------------------------------------------------------------
 */
static AsyncWriterFd *
AsyncWriterFdCacheFind(AsyncWriterFdCache *cachePtr, int fd)
{
    size_t slot = ((unsigned int)fd ^ ((unsigned int)fd >> 6)) & cachePtr->mask;
    AsyncWriterFd *fdPtr;

    while ((fdPtr = cachePtr->entries[slot]) != NULL) {
        if (fdPtr->fd == fd) {
            break;
        }
        slot = (slot + 1u) & cachePtr->mask;
    }
    return fdPtr;
}

static void
AsyncWriterFdCachePut(AsyncWriterFdCache *cachePtr, AsyncWriterFd *fdPtr)
{
    size_t slot;

    if (cachePtr->count * 2u >= cachePtr->mask + 1u) {
        size_t oldSize = cachePtr->mask + 1u;
        AsyncWriterFd **oldEntries = cachePtr->entries;

        cachePtr->mask = oldSize * 2u - 1u;
        cachePtr->entries = ns_calloc(cachePtr->mask + 1u, sizeof(AsyncWriterFd *));
        cachePtr->count = 0u;
        for (size_t i = 0u; i < oldSize; i++) {
            if (oldEntries[i] != NULL) {
                AsyncWriterFdCachePut(cachePtr, oldEntries[i]);
            }
        }
        ns_free(oldEntries);
    }
    slot = ((unsigned int)fdPtr->fd ^ ((unsigned int)fdPtr->fd >> 6)) & cachePtr->mask;
    while (cachePtr->entries[slot] != NULL) {
        slot = (slot + 1u) & cachePtr->mask;
    }
    cachePtr->entries[slot] = fdPtr;
    cachePtr->count++;
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncWriterFdCacheRemember --
 *
 *      Remember a resolved cache miss and dispose of a losing candidate.
 *      Another producer may have registered that descriptor first. Called
 *      after releasing the queue mutex, including the timeout/error path.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      May grow the private cache or free an unpublished candidate.
 *      Registered entries remain process-owned.
 *
 *----------------------------------------------------------------------
 */
static void
AsyncWriterFdCacheRemember(AsyncWriterFdCache *cachePtr, AsyncWriterFd *fdPtr,
                           AsyncWriterFd *candidate)
{
    if (candidate != NULL && candidate != fdPtr) {
        ns_free(candidate);
    }
    if (fdPtr != NULL) {
        AsyncWriterFdCachePut(cachePtr, fdPtr);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncWriterBatchFlush --
 *
 *      Write and clear a consumer-owned staging buffer before changing
 *      descriptors, reaching the batch limit, or acknowledging a drain.
 *      The caller owns the buffer and its counters. This function must be
 *      called without the queue mutex.
 *
 * Results:
 *      None. Write failures are reported directly to stderr by the write
 *      helper, avoiding recursion through the logging subsystem.
 *
 * Side effects:
 *      Performs file I/O, publishes the completed FIFO prefix, and
 *      resets the supplied buffer length and job
 *      count, including on write failure.
 *
 *----------------------------------------------------------------------
 */
static void
AsyncWriterBatchFlush(AsyncWriter *writerPtr, int fd,
                      const char *buffer, size_t *lengthPtr, size_t *jobsPtr)
{
    if (*jobsPtr > 0u) {
        (void)AsyncWriteSynchronous(fd, buffer, *lengthPtr);
        writerPtr->completedCount += *jobsPtr;
        Ns_AtomicUint64StoreRelease(&writerPtr->completed, writerPtr->completedCount);
        *lengthPtr = 0u;
        *jobsPtr = 0u;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncWriterBatchThread --
 *
 *      Run the asynchronous file consumer for both writer configurations.
 *      With batching enabled, collect wakeups for a fixed interval, detach
 *      once, and combine consecutive records up to the byte limit. With
 *      batching disabled, detach immediately and write individual records.
 *
 *      A lifecycle-only atomic signal bypasses collection during a drain.
 *      Intermediate wakeups and timer expiration acquire no queue locks.
 *      Completion advances only through a contiguous FIFO prefix; batches
 *      must not combine a descriptor's records across intervening requests.
 *      Queue state is sampled while detaching under the queue mutex. In
 *      particular, shutdown can only end the loop after its sampled drain
 *      has completed and been acknowledged, never through a later unlocked
 *      shutdown check. Producers retain the existing admission/wakeup path.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Writes and releases queued requests, optionally allocates a staging
 *      buffer, updates queue statistics, and acknowledges drain completion.
 *      File I/O is always performed outside the queue mutex.
 *
 *----------------------------------------------------------------------
 */
static void
AsyncWriterBatchThread(SpoolerQueue *queuePtr, AsyncWriter *writerPtr)
{
    char       *buffer = writerPtr->batchsize > 0u ? ns_malloc(writerPtr->batchsize) : NULL;
    size_t      length = 0u, jobs = 0u;
    int         fd = NS_INVALID_FD;
    PollData    pdata;
    bool        shutdown = NS_FALSE;

    PollCreate(&pdata);
    while (!shutdown) {
        AsyncWriteData *listPtr, *fifoPtr = NULL;
        bool            stopped;
        Ns_Time         deadline;
        int             timeout = 30000;
        bool            collecting = NS_FALSE;

        for (;;) {
            PollReset(&pdata);
            (void)PollSet(&pdata, queuePtr->pipe[0], (short)POLLIN, NULL);
            (void)PollWait(&pdata, timeout);
            if (PollIn(&pdata, 0)) {
                char trigger;

                if (ns_recv(queuePtr->pipe[0], &trigger, 1u, 0) != 1) {
                    Ns_Fatal("asynclogwriter: trigger ns_recv() failed: %s",
                             ns_sockstrerror(ns_sockerrno));
                }
                if (!collecting) {
                    Ns_GetTime(&deadline);
                    Ns_IncrTime(&deadline, writerPtr->flushinterval.sec,
                                writerPtr->flushinterval.usec);
                    collecting = NS_TRUE;
                }
            }
            if ((writerPtr->batchsize == 0u && collecting)
                || Ns_AtomicUint32LoadAcquire(&writerPtr->drainRequested) != 0u) {
                break;
            }
            if (collecting) {
                Ns_Time now, diff;

                Ns_GetTime(&now);
                if (Ns_DiffTime(&deadline, &now, &diff) <= 0) {
                    break;
                }
                timeout = (int)(diff.sec * 1000 + (diff.usec + 999) / 1000);
            }
        }

        Ns_MutexLock(&queuePtr->lock);
        listPtr = queuePtr->sockPtr;
        queuePtr->sockPtr = NULL;
        writerPtr->dequeued += writerPtr->queued;
        writerPtr->queued = 0u;
        stopped = queuePtr->stopped;
        shutdown = queuePtr->shutdown;
        Ns_MutexUnlock(&queuePtr->lock);

        while (listPtr != NULL) {
            AsyncWriteData *nextPtr = listPtr->nextPtr;

            Push(listPtr, fifoPtr);
            listPtr = nextPtr;
        }
        while (fifoPtr != NULL) {
            AsyncWriteData *curPtr = fifoPtr;

            fifoPtr = curPtr->nextPtr;
            if (jobs > 0u
                && (fd != curPtr->fd
                    || curPtr->bufsize > writerPtr->batchsize - length)) {
                AsyncWriterBatchFlush(writerPtr, fd, buffer, &length, &jobs);
            }
            if (curPtr->bufsize >= writerPtr->batchsize) {
                (void)AsyncWriteSynchronous(curPtr->fd, curPtr->data, curPtr->bufsize);
                Ns_AtomicUint64StoreRelease(&writerPtr->completed, ++writerPtr->completedCount);
            } else {
                fd = curPtr->fd;
                memcpy(buffer + length, curPtr->data, curPtr->bufsize);
                length += curPtr->bufsize;
                jobs++;
                if (length == writerPtr->batchsize) {
                    AsyncWriterBatchFlush(writerPtr, fd, buffer, &length, &jobs);
                }
            }
            AsyncWriterRelease(curPtr);
        }
        if (jobs > 0u) {
            AsyncWriterBatchFlush(writerPtr, fd, buffer, &length, &jobs);
        }
        if (stopped) {
            Ns_MutexLock(&queuePtr->lock);
            writerPtr->drained = NS_TRUE;
            if (!queuePtr->shutdown) {
                Ns_AtomicUint32StoreRelease(&writerPtr->drainRequested, 0u);
                /* A timed-out pause relinquished ownership without reopening
                 * admission while the old drain was still in progress.
                 */
                if (writerPtr->pauses == 0u) {
                    queuePtr->stopped = NS_FALSE;
                }
            }
            Ns_CondBroadcast(&queuePtr->cond);
            Ns_MutexUnlock(&queuePtr->lock);
        }
    }
    ns_free(buffer);
    PollFree(&pdata);
    Ns_Log(Notice, "exiting");
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncWriterThread --
 *
 *      Thread entry point for asynchronous writes to log files
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Write to files.
 *
 *----------------------------------------------------------------------
 */
static void
AsyncWriterThread(void *arg)
{
    SpoolerQueue *queuePtr = (SpoolerQueue *)arg;
    AsyncWriter  *writerPtr = AsyncWriterGet();

    assert(writerPtr != NULL);

    Ns_ThreadSetName("-asynclogwriter%d-", queuePtr->id);
    queuePtr->threadName = Ns_ThreadGetName();

    AsyncWriterBatchThread(queuePtr, writerPtr);
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncLogfileWriteObjCmd -
 *
 *      Implements "ns_asynclogfile write" command.  Write to a file
 *      descriptor via async writer thread.  The command handles partial write
 *      operations internally.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
AsyncLogfileWriteObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int               result = TCL_OK, binary = (int)NS_FALSE, sanitize;
    Tcl_Obj          *stringObj;
    int               fd = 0;
    static Ns_ObjvTable sanitizeValues[] = {
        {"0",  0u},
        {"1",  1u},
        {"2",  2u},
        {"3",  3u},
        {NULL, 0u}
    };

    Ns_ObjvValueRange fd_range = {0, INT_MAX};
    Ns_ObjvSpec opts[] = {
        {"-binary",    Ns_ObjvBool,  &binary,   INT2PTR(NS_TRUE)},
        {"-sanitize",  Ns_ObjvIndex, &sanitize, &sanitizeValues},
        {NULL, NULL, NULL, NULL}
    };
    Ns_ObjvSpec args[] = {
        {"fd",   Ns_ObjvInt, &fd,        &fd_range},
        {"line", Ns_ObjvObj, &stringObj, NULL},
        {NULL, NULL, NULL, NULL}
    };

    /*
     * Take the config value as default for "-sanitize", but let the used
     * override it on a per-case basis.
     */
    sanitize = nsconf.sanitize_logfiles;

    if (unlikely(Ns_ParseObjv(opts, args, interp, 2, objc, objv) != NS_OK)) {
        result = TCL_ERROR;

    } else {
        const char   *buffer;
        TCL_SIZE_T    length;

        if (binary == (int)NS_TRUE || NsTclObjIsByteArray(stringObj)) {
            buffer = (const char *) Tcl_GetByteArrayFromObj(stringObj, &length);
        } else {
            buffer = Tcl_GetStringFromObj(stringObj, &length);
        }
        if (length > 0) {
            Ns_ReturnCode rc;

            if (sanitize > 0) {
                Tcl_DString ds;
                bool        lastCharNewline = (buffer[length-1] == '\n');

                Tcl_DStringInit(&ds);
                if (lastCharNewline) {
                    length --;
                }
                Ns_DStringAppendPrintable(&ds,
                                          sanitize == 2,
                                          sanitize == 3,
                                          buffer, (size_t)length);
                if (lastCharNewline) {
                    Tcl_DStringAppend(&ds, "\n", 1);
                }
                rc = NsAsyncWrite(fd, ds.string, (size_t)ds.length);
                Tcl_DStringFree(&ds);

            } else {
                rc = NsAsyncWrite(fd, buffer, (size_t)length);
            }

            if (rc != NS_OK) {
                Ns_TclPrintfResult(interp, "ns_asynclogfile: error during write operation on fd %d: %s",
                                   fd, Tcl_PosixError(interp));
                result = TCL_ERROR;
            }
        } else {
            result = TCL_OK;
        }
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncLogfileOpenObjCmd -
 *
 *      Implements "ns_asynclogfile open" command.  The command opens a
 *      write-only log file and return a thread-shareable handle (actually a
 *      numeric file descriptor) which can be used in subsequent "write" or
 *      "close" operations.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
AsyncLogfileOpenObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int          result = TCL_OK;
    unsigned int flags = O_APPEND;
    char        *fileNameString;
    Tcl_Obj     *flagsObj = NULL;
    Ns_ObjvTable flagTable[] = {
        {"APPEND", O_APPEND},
        {"EXCL",   O_EXCL},
#ifdef O_DSYNC
        {"DSYNC",  O_DSYNC},
#endif
#ifdef O_SYNC
        {"SYNC",   O_SYNC},
#endif
        {"TRUNC",  O_TRUNC},
        {NULL,     0u}
    };
    Ns_ObjvSpec args[] = {
        {"filename", Ns_ObjvString, &fileNameString, NULL},
        {"?mode",    Ns_ObjvObj,    &flagsObj, NULL},
        //{"mode", Ns_ObjvString, &mode, NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (unlikely(Ns_ParseObjv(NULL, args, interp, 2, objc, objv) != NS_OK)) {
        result = TCL_ERROR;

    } else if (flagsObj != NULL) {
        Tcl_Obj  **ov;
        TCL_SIZE_T oc;

        result = Tcl_ListObjGetElements(interp, flagsObj, &oc, &ov);
        if (result == TCL_OK && oc > 0) {
            TCL_SIZE_T i;
            int        opt;

            flags = 0u;
            for (i = 0; i < oc; i++) {
                result = Tcl_GetIndexFromObjStruct(interp, ov[i], flagTable,
                                                   (int)sizeof(flagTable[0]),
                                                   "flag", 0, &opt);
                if (result != TCL_OK) {
                    break;
                } else {
                    flags = flagTable[opt].value;
                }
            }
        }
    }

    if (result == TCL_OK) {
        int fd;

        fd = ns_open(fileNameString, (int)(O_CREAT | O_WRONLY | O_CLOEXEC | flags), 0644);

        if (unlikely(fd == NS_INVALID_FD)) {
            Ns_TclPrintfResult(interp, "could not open file '%s': %s",
                               fileNameString, Tcl_PosixError(interp));
            result = TCL_ERROR;
        } else {
            /*
             * Return the open descriptor to Tcl.  Ownership is transferred to
             * the caller, which is responsible for closing it via the async
             * writer/logfile close path.
             */
            // @infer-ignore PULSE_RESOURCE_LEAK
            Tcl_SetObjResult(interp, Tcl_NewIntObj(fd));
        }
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncLogfileCloseObjCmd -
 *
 *      Implements "ns_asynclogfile close" command.  Close the logfile
 *      previously created via "ns_asynclogfile open".
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
AsyncLogfileCloseObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int               fd = 0, result = TCL_OK;
    Ns_ObjvValueRange range = {0, INT_MAX};
    Ns_ObjvSpec args[] = {
        {"fd", Ns_ObjvInt, &fd, &range},
        {NULL, NULL, NULL, NULL}
    };

    if (unlikely(Ns_ParseObjv(NULL, args, interp, 2, objc, objv) != NS_OK)) {
        result = TCL_ERROR;

    } else {
        AsyncWriter *writerPtr = AsyncWriterGet();
        bool asyncWriterEnabled = writerPtr != NULL;
        int rc;

        /* Drain staged records before fd can be closed and reused. */
        if (asyncWriterEnabled && NsAsyncWriterQueueDisable(NS_FALSE) != NS_OK) {
            Ns_TclPrintfResult(interp, "could not drain async writer before closing fd %d", fd);
            return TCL_ERROR;
        }
        rc = ns_close(fd);

        if (rc != 0) {
            Ns_TclPrintfResult(interp, "could not close fd %d: %s",
                               fd, Tcl_PosixError(interp));
            result = TCL_ERROR;
        }
        if (asyncWriterEnabled) {
            NsAsyncWriterQueueEnable();
        }
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * AsyncLogfileStatsObjCmd --
 *
 *      Implements "ns_asynclogfile stats".  Return current gauges for the
 *      asynchronous logfile writer.
 *
 *      The reported values describe the global async writer queue:
 *
 *        queued   - async write jobs submitted to the writer queue but not
 *                   yet adopted by the async writer thread.
 *
 *        writing  - async write jobs currently active in the async writer
 *                   thread.
 *
 *      The result is empty when the asynchronous writer is disabled.
 *
 * Results:
 *      Standard Tcl result.  On success, the interpreter result is a
 *      dictionary-style list with the current async writer gauges.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
AsyncLogfileStatsObjCmd
(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int   result = TCL_OK;

    if (unlikely(Ns_ParseObjv(NULL, NULL, interp, 2, objc, objv) != NS_OK)) {
        result = TCL_ERROR;

    } else {
        Tcl_Obj     *listObj = Tcl_NewListObj(0, NULL);
        AsyncWriter *writerPtr = AsyncWriterGet();

        if (writerPtr != NULL) {
            SpoolerQueue *queuePtr = writerPtr->firstPtr;
            size_t        queued;
            uint64_t      writing;

            /*
             * Freeze enqueue and detachment while sampling the completed
             * FIFO prefix. Only the count is needed, so a relaxed load
             * suffices. The writer never holds this lock during file I/O.
             */
            Ns_MutexLock(&queuePtr->lock);
            queued = writerPtr->queued;
            writing = writerPtr->dequeued - Ns_AtomicUint64LoadRelaxed(&writerPtr->completed);
            Ns_MutexUnlock(&queuePtr->lock);

            Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_writing));
            Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj((Tcl_WideInt)writing));

            Tcl_ListObjAppendElement(interp, listObj, NsAtomObj(NS_ATOM_queued));
            Tcl_ListObjAppendElement(interp, listObj, Tcl_NewWideIntObj((Tcl_WideInt)queued));
        }
        Tcl_SetObjResult(interp, listObj);
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * NsTclAsyncLogfileObjCmd -
 *
 *      Wrapper for "ns_asynclogfile open|write|close" commands.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
int
NsTclAsyncLogfileObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    const Ns_SubCmdSpec subcmds[] = {
        {"open",  AsyncLogfileOpenObjCmd},
        {"write", AsyncLogfileWriteObjCmd},
        {"close", AsyncLogfileCloseObjCmd},
        {"stats", AsyncLogfileStatsObjCmd},
        {NULL, NULL}
    };

    return Ns_SubcmdObjv(subcmds, clientData, interp, objc, objv);
}


/*
 *----------------------------------------------------------------------
 *
 * LookupDriver --
 *
 *      Find a matching driver for the specified protocol and optionally the
 *      specified driver name.
 *
 * Results:
 *      Driver pointer or NULL on failure.
 *
 * Side effects:
 *      When no driver is found, an error is left in the interp result.
 *
 *----------------------------------------------------------------------
 */
static Driver *
LookupDriver(Tcl_Interp *interp, const char* protocol, const char *driverName)
{
    Driver *drvPtr;

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(protocol != NULL);

    for (drvPtr = firstDrvPtr; drvPtr != NULL;  drvPtr = drvPtr->nextPtr) {
        Ns_Log(DriverDebug, "... check Driver proto <%s> server '%s' name '%s' location '%s'",
               drvPtr->protocol, drvPtr->server, drvPtr->threadName, drvPtr->location);

        if (STREQ(drvPtr->protocol, protocol)) {
            if (driverName == NULL) {
                /*
                 * If there is no driver name given, take the first driver
                 * with the matching protocol.
                 */
                break;
            } else if (STREQ(drvPtr->moduleName, driverName)) {
                /*
                 * The driver name (name of the loaded module) is equal
                 */
                break;
            }
        }
    }

    if (drvPtr == NULL) {
        if (driverName != NULL) {
            Ns_TclPrintfResult(interp, "no driver for protocol '%s' & driver name '%s' found.", protocol, driverName);
        } else {
            Ns_TclPrintfResult(interp, "no driver for protocol '%s' found.", protocol);
        }
    }

    return drvPtr;
}

/*
 *----------------------------------------------------------------------
 *
 * NSDriverClientOpen --
 *
 *      Open a client HTTP connection using the driver interface.  The
 *      passed-in Tcl_Dstring is used as a temporary structure and as to be
 *      initialized/freed by the caller.
 *
 * Results:
 *      Tcl return code.
 *
 * Side effects:
 *      Opening a connection
 *
 *----------------------------------------------------------------------
 */
int
NSDriverClientOpen(Tcl_Interp *interp, const char *driverName,
                   const char *url, const char *httpMethod, const char *version,
                   const char *udsPath,
                   const Ns_Time *timeoutPtr, Tcl_DString *dsPtr,
                   Ns_URL *parsedUrlPtr, Sock **sockPtrPtr)
{
    const char *errorMsg = NULL;
    int         result = TCL_OK;

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(url != NULL);
    NS_NONNULL_ASSERT(httpMethod != NULL);
    NS_NONNULL_ASSERT(version != NULL);
    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(parsedUrlPtr != NULL);
    NS_NONNULL_ASSERT(sockPtrPtr != NULL);

    /*
     * Copy the passed in url into the scratch area provided by the
     * Tcl_DString to be able to cut it into pieces.
     */
    Tcl_DStringAppend(dsPtr, url, TCL_INDEX_NONE);

    /*
     * We need here a fully qualified URL, otherwise raise an error
     */
    if (unlikely(Ns_ParseUrl(dsPtr->string, NS_FALSE, parsedUrlPtr, &errorMsg) != NS_OK)
        || parsedUrlPtr->protocol == NULL
        || parsedUrlPtr->host == NULL
        || parsedUrlPtr->path == NULL
        || parsedUrlPtr->tail == NULL
        ) {
        Ns_Log(Notice, "driver: invalid URL '%s' passed to NSDriverClientOpen: %s", url, errorMsg);
        result = TCL_ERROR;

    } else {
        Driver        *drvPtr;
        unsigned short portNr = 0u; /* make static checker happy */
        NS_SOCKET      sock = NS_INVALID_SOCKET;
        Ns_ReturnCode  status = NS_OK;
        const char    *address;

        assert(parsedUrlPtr->protocol != NULL);
        assert(parsedUrlPtr->host != NULL);
        assert(parsedUrlPtr->path != NULL);
        assert(parsedUrlPtr->tail != NULL);

        /*
         * Find a matching driver for the specified protocol and optionally
         * the specified driver name. If we have a path to a Unix Domain
         * Socket provided, we know we have to use the plain "HTTP" driver
         * (nssock).
         */
        if (udsPath != NULL) {
            address = udsPath;
            drvPtr = LookupDriver(interp, "http", driverName);
            if (unlikely(drvPtr == NULL)) {
                result = TCL_ERROR;
            } else {
                sock = Ns_SockConnectUnix(udsPath, SOCK_STREAM, &status);
            }

        } else {
            address = parsedUrlPtr->host;
            drvPtr = LookupDriver(interp, parsedUrlPtr->protocol, driverName);
            if (unlikely(drvPtr == NULL)) {
                result = TCL_ERROR;

            } else if (parsedUrlPtr->port != NULL) {
                portNr = (unsigned short) strtol(parsedUrlPtr->port, NULL, 10);

            } else if (drvPtr->defport != 0u) {
                /*
                 * Get the default port from the driver structure;
                 */
                portNr = drvPtr->defport;

            } else {
                Ns_TclPrintfResult(interp, "no default port for protocol '%s' defined", parsedUrlPtr->protocol);
                result = TCL_ERROR;
            }

            if (result == TCL_OK) {
                sock = Ns_SockTimedConnect2(parsedUrlPtr->host, portNr, NULL, 0u, timeoutPtr, &status);
            }
        }

        if (sock == NS_INVALID_SOCKET) {
            Ns_SockConnectError(interp, address, portNr, status, timeoutPtr);
            result = TCL_ERROR;

        } else {
            Tcl_DString  urlds, *urldsPtr = &urlds;
            Request     *reqPtr;
            Sock        *sockPtr;
            const char  *path;

            assert(drvPtr != NULL);

            sockPtr = SockNew(drvPtr);
            sockPtr->sock = sock;
            sockPtr->servPtr  = drvPtr->servPtr != NULL
                ? drvPtr->servPtr
                : NsGetInterpData(interp)->servPtr;

            sockPtr->reqPtr = RequestNew();

            Ns_GetTime(&sockPtr->acceptTime);
            reqPtr = sockPtr->reqPtr;

            Tcl_DStringInit(urldsPtr);
            Tcl_DStringAppend(urldsPtr, httpMethod, TCL_INDEX_NONE);
            Ns_StrToUpper(urldsPtr->string);
            Tcl_DStringAppend(urldsPtr, " /", 2);
            path = parsedUrlPtr->path;
            if (*path != '\0') {
                if (*path == '/') {
                    path ++;
                }
                Tcl_DStringAppend(urldsPtr, path, TCL_INDEX_NONE);
                Tcl_DStringAppend(urldsPtr, "/", 1);
            }
            Tcl_DStringAppend(urldsPtr, parsedUrlPtr->tail, TCL_INDEX_NONE);
            if (parsedUrlPtr->query != NULL) {
                Tcl_DStringAppend(urldsPtr, "?", 1);
                Tcl_DStringAppend(urldsPtr, parsedUrlPtr->query, TCL_INDEX_NONE);
            }
            if (parsedUrlPtr->fragment != NULL) {
                Tcl_DStringAppend(urldsPtr, "#", 1);
                Tcl_DStringAppend(urldsPtr, parsedUrlPtr->fragment, TCL_INDEX_NONE);
            }

            Tcl_DStringAppend(urldsPtr, " HTTP/", 6);
            Tcl_DStringAppend(urldsPtr, version, TCL_INDEX_NONE);

            reqPtr->request.line = Ns_DStringExport(urldsPtr);
            reqPtr->request.method = ns_strdup(httpMethod);
            reqPtr->request.protocol = ns_strdup(parsedUrlPtr->protocol);
            reqPtr->request.host = ns_strdup(parsedUrlPtr->host);
            reqPtr->request.query = (parsedUrlPtr->query != NULL) ? ns_strdup(parsedUrlPtr->query+1) : NULL;
            reqPtr->request.fragment = (parsedUrlPtr->fragment != NULL) ? ns_strdup(parsedUrlPtr->fragment) : NULL;

            Ns_Log(Debug, "REQUEST LINE <%s> query <%s> fragment <%s>",
                   reqPtr->request.line, reqPtr->request.query, reqPtr->request.fragment);

            *sockPtrPtr = sockPtr;
        }
    }

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * NSDriverSockNew --
 *
 *      Create a Sock structure based on the driver interface
 *
 * Results:
 *      Tcl return code.
 *
 * Side effects:
 *      Accepting a connection
 *
 *----------------------------------------------------------------------
 */
int
NSDriverSockNew(Tcl_Interp *interp, NS_SOCKET sock,
                 const char *protocol, const char *driverName, const char *methodName,
                 Sock **sockPtrPtr)
{
    int     result = TCL_OK;
    Driver *drvPtr;

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(protocol != NULL);
    NS_NONNULL_ASSERT(methodName != NULL);
    NS_NONNULL_ASSERT(sockPtrPtr != NULL);

    drvPtr = LookupDriver(interp, protocol, driverName);
    if (drvPtr == NULL) {
        result = TCL_ERROR;
    } else {
        Sock        *sockPtr;
        Tcl_DString  ds, *dsPtr = &ds;
        Request     *reqPtr;

        sockPtr = SockNew(drvPtr);
        sockPtr->servPtr  = drvPtr->servPtr != NULL
            ? drvPtr->servPtr
            : NsGetInterpData(interp)->servPtr;

        sockPtr->sock = sock;
        sockPtr->reqPtr = RequestNew();

        // peerAddr is missing

        Ns_GetTime(&sockPtr->acceptTime);
        reqPtr = sockPtr->reqPtr;

        Tcl_DStringInit(dsPtr);
        Tcl_DStringAppend(dsPtr, methodName, TCL_INDEX_NONE);
        Ns_StrToUpper(dsPtr->string);

        reqPtr->request.line = Ns_DStringExport(dsPtr);
        reqPtr->request.method = ns_strdup(methodName);
        reqPtr->request.protocol = ns_strdup(protocol);
        reqPtr->request.host = NULL;
        reqPtr->request.query = NULL;
        reqPtr->request.fragment = NULL;
        /* Ns_Log(Notice, "REQUEST LINE <%s>", reqPtr->request.line);*/

        *sockPtrPtr = sockPtr;
    }

    return result;
}

/*
 * Local Variables:
 * mode: c
 * c-basic-offset: 4
 * fill-column: 78
 * indent-tabs-mode: nil
 * End:
 */
