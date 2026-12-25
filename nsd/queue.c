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
 * queue.c --
 *
 *  Routines for the managing the virtual server connection queue
 *  and service threads.
 */

#include "nsd.h"

#define NS_POOL_FULL_NOTICE_INTERVAL_SEC 60
#define NS_POOL_FULL_TIMING_WINDOW_US     INT64_C(5000000)
#define NS_POOL_FULL_TIMING_MIN_US        INT64_C(100000)
#define NS_POOL_FULL_TIMING_MAX           16u

#define CONN_CREATE_BELOW_MINIMUM           0x01u
#define CONN_CREATE_ABOVE_LOW_WATERMARK     0x02u
#define CONN_CREATE_OVERLAP_HIGH_WATERMARK  0x04u

/*
 * Locate types for this file.
 */

typedef struct ConnThreadCreateLog {
    const char  *caller;
    const char  *dispatch;
    unsigned int reason;
    int          current;
    int          waiting;
} ConnThreadCreateLog;

typedef struct PoolFullTiming {
    int64_t startedUs;
    int64_t traceFilterEndUs;
    int64_t voidTraceEndUs;
    int64_t traceEndUs;
    int64_t cleanupStartUs;
    int64_t cleanupEndUs;
    NsFilterTiming slowestTraceFilter;
    int responseStatus;
    bool viaWriter;
} PoolFullTiming;

/*
 * Local functions defined in this file
 */

static int64_t PoolFullTimingNow(void);
static void LogPoolFullTiming(const Conn *connPtr, const PoolFullTiming *timingPtr)
    NS_GNUC_NONNULL(1,2);

static void ConnRun(Conn *connPtr)
    NS_GNUC_NONNULL(1);

static void CreateConnThread(ConnPool *poolPtr, const ConnThreadCreateLog *logPtr)
    NS_GNUC_NONNULL(1);

static void AppendPhaseDuration(Tcl_Obj *listObj, NsAtomId name, uint64_t start, uint64_t end)
    NS_GNUC_NONNULL(1);
static void AppendActiveTimings(Tcl_DString *dsPtr, Conn *connPtr)
    NS_GNUC_NONNULL(1,2);
static void AppendConn(Tcl_DString *dsPtr, Conn *connPtr, NsConnState state, bool checkforproxy, bool logidentifier, bool timings)
    NS_GNUC_NONNULL(1);
static void AppendConnList(Tcl_DString *dsPtr, Conn *firstPtr, NsConnState state, bool checkforproxy, bool logidentifier, bool timings)
    NS_GNUC_NONNULL(1);

static bool ReserveConnThread(ConnPool *poolPtr, ConnThreadCreateLog *logPtr, bool admitted)
    NS_GNUC_NONNULL(1,2);

static void LogConnThreadCreate(const ConnPool *poolPtr, const ConnThreadCreateLog *logPtr)
    NS_GNUC_NONNULL(1,2);

static void WakeupConnThreads(ConnPool *poolPtr)
    NS_GNUC_NONNULL(1);

static Ns_ReturnCode MapspecParse(Tcl_Interp *interp, Tcl_Obj *mapspecObj, char **method, char **url,
                                  NsUrlSpaceContextSpec **specPtr)
    NS_GNUC_NONNULL(2,3,4,5);

static int ServerMaxThreadsObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                                  ConnPool *poolPtr, TCL_SIZE_T nargs)
    NS_GNUC_NONNULL(2,4,5);

static int ServerMinThreadsObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                                  ConnPool *poolPtr, TCL_SIZE_T nargs)
    NS_GNUC_NONNULL(2,4,5);


static int ServerConnectionRateLimitObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                                           ConnPool *poolPtr, TCL_SIZE_T nargs)
    NS_GNUC_NONNULL(2,4,5);


static int ServerPoolRateLimitObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                                     ConnPool *poolPtr, TCL_SIZE_T nargs)
    NS_GNUC_NONNULL(2,4,5);


static int ServerMapObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                           NsServer  *servPtr, ConnPool *poolPtr, TCL_SIZE_T nargs)
    NS_GNUC_NONNULL(2,4,5,6);

static int ServerMappedObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                              NsServer *servPtr, TCL_SIZE_T nargs)
    NS_GNUC_NONNULL(2,4,5);

static int ServerModulesObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                              NsServer *servPtr, TCL_SIZE_T nargs)
    NS_GNUC_NONNULL(2,4,5);

static int ServerUnmapObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                             NsServer *servPtr, TCL_SIZE_T nargs)
    NS_GNUC_NONNULL(2,4,5);

static void ConnThreadSetName(const char *server, const char *pool, uintptr_t threadId, uintptr_t connId)
    NS_GNUC_NONNULL(1,2);

static int ServerListActiveCmd(Tcl_DString *dsPtr, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                               ConnPool *poolPtr, TCL_SIZE_T nargs)
    NS_GNUC_NONNULL(1,2,4,5);
static int ServerListAllCmd(Tcl_DString *dsPtr, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                            ConnPool *poolPtr, TCL_SIZE_T nargs)
    NS_GNUC_NONNULL(1,2,4,5);
static int ServerListQueuedCmd(Tcl_DString *dsPtr, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                               ConnPool *poolPtr, TCL_SIZE_T nargs)
    NS_GNUC_NONNULL(1,2,4,5);

static void ServerListActive(Tcl_DString *dsPtr, ConnPool *poolPtr, bool checkforproxy, bool logidentifier, bool timings)
    NS_GNUC_NONNULL(1,2);

static void ServerListQueued(Tcl_DString *dsPtr, ConnPool *poolPtr)
    NS_GNUC_NONNULL(1,2);

static int SetPoolAttribute(Tcl_Interp *interp, TCL_SIZE_T nargs, ConnPool *poolPtr, int *valuePtr, int value)
    NS_GNUC_NONNULL(1,3,4);

static Ns_WalkProc WalkCallback;

/*
 * Static variables defined in this file.
 */

static Ns_Tls argtls = NULL;
static int    poolid = 0;

/*
 * Debugging stuff
 */
#define ThreadNr(poolPtr, argPtr) (int)(((argPtr) - (poolPtr)->tqueue.args))

#if 0
static void ConnThreadQueuePrint(ConnPool *poolPtr, char *key) {
    ConnThreadArg *aPtr;

    fprintf(stderr, "%s: thread queue (idle %d): ", key, poolPtr->threads.idle);
    Ns_MutexLock(&poolPtr->tqueue.lock);
    for (aPtr = poolPtr->tqueue.nextPtr; aPtr; aPtr = aPtr->nextPtr) {
        fprintf(stderr, "[%d] state %d, ", ThreadNr(poolPtr, aPtr), Ns_AtomicUint32LoadRelaxed(&aPtr->state));
    }
    Ns_MutexUnlock(&poolPtr->tqueue.lock);
    fprintf(stderr, "\n");
}
#endif


/*
 *----------------------------------------------------------------------
 *
 * NsInitQueue --
 *
 *      Init connection queue.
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
NsInitQueue(void)
{
    Ns_TlsAlloc(&argtls, NULL);
    poolid = Ns_UrlSpecificAlloc();
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_GetConn --
 *
 *      Return the current connection in this thread.
 *
 * Results:
 *      Pointer to conn or NULL.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

Ns_Conn *
Ns_GetConn(void)
{
    const ConnThreadArg *argPtr;

    argPtr = Ns_TlsGet(&argtls);
    return ((argPtr != NULL) ? ((Ns_Conn *) argPtr->connPtr) : NULL);
}


/*
 *----------------------------------------------------------------------
 *
 * NsMapPool --
 *
 *      Map a method/URL to the given pool.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Requests for given URL's will be serviced by given pool.
 *
 *----------------------------------------------------------------------
 */

void
NsMapPool(ConnPool *poolPtr, const char *mapString, unsigned int flags)
{
    const char            *server;
    char                  *method, *url;
    Tcl_Obj               *mapspecObj;
    NsUrlSpaceContextSpec *specPtr;

    NS_NONNULL_ASSERT(poolPtr != NULL);
    NS_NONNULL_ASSERT(mapString != NULL);

    mapspecObj = Tcl_NewStringObj(mapString, TCL_INDEX_NONE);
    server = poolPtr->servPtr->server;

    Tcl_IncrRefCount(mapspecObj);
    if (MapspecParse(NULL, mapspecObj, &method, &url, &specPtr) == NS_OK) {
        Ns_UrlSpecificSet2(server, method, url, poolid, poolPtr, flags, NULL, specPtr);

    } else {
        Ns_Log(Warning,
               "invalid mapspec '%s'; must be 2- or 3-element list "
               "containing HTTP method, URL, and optionally a filtercontext",
               mapString);
    }
    Tcl_DecrRefCount(mapspecObj);
}

/*
 *----------------------------------------------------------------------
 *
 * NsPoolName --
 *
 *      Return a printable pool name. In essence, it translates the empty pool
 *      name (the default pool) to the string "defaullr" for printing
 *      purposes.
 *
 * Results:
 *      Printable string.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

const char *
NsPoolName(const char *poolName)
{
    const char *result;

    NS_NONNULL_ASSERT(poolName != NULL);

    if (*poolName == '\0') {
        result = "default";
    } else {
        result = poolName;
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * NsPoolAllocateThreadSlot --
 *
 *      Allocate a thread slot for this pool. When bandwidth management is
 *      activated for a pool, one has to aggregate the pool data from multiple
 *      writer threads. This happens via slots allocated to the
 *      threads. Currently, writer threads only exit when the server goes
 *      down, so there is no need to reuse slots from writer thread, and the
 *      associated slots are stable once allocated. This function will be
 *      called only once per writer thread and pool. The thread ID will become
 *      necessary, when the writer threads are dynamic.
 *
 * Results:
 *      Allocated slot id for this thread.
 *
 * Side effects:
 *      Maybe the DList allocates additional memory.
 *
 *----------------------------------------------------------------------
 */
size_t
NsPoolAllocateThreadSlot(ConnPool *poolPtr, uintptr_t UNUSED(threadID))
{
    Ns_DList *dlPtr;

    dlPtr = &(poolPtr->rate.writerRates);

    /*
     * Appending must be locked, since in rare cases, a realloc might happen
     * under the hood when appending
     */
    Ns_MutexLock(&poolPtr->rate.lock);
    Ns_DListAppend(dlPtr, 0u);
    Ns_MutexUnlock(&poolPtr->rate.lock);

    return (dlPtr->size - 1u);
}

/*
 *----------------------------------------------------------------------
 *
 * NsPoolTotalRate --
 *
 *      Calculate the total rate form all writer threads. The function simply
 *      adds the data from all allocated slots and reports the number of
 *      associated writer threads for estimating rates per writer threads.
 *
 * Results:
 *      Actual total rate for a pool (sum of rates per writer thread).
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
int
NsPoolTotalRate(ConnPool *poolPtr, size_t slot, int rate, int *writerThreadCount)
{
    Ns_DList *dlPtr;
    size_t    i;
    uintptr_t totalRate = 0u;

    assert(rate >= 0);

    dlPtr = &(poolPtr->rate.writerRates);
    dlPtr->data[slot] = UINT2PTR(rate);

    Ns_MutexLock(&poolPtr->rate.lock);
    for (i = 0u; i < dlPtr->size; i ++) {
        totalRate = totalRate + (uintptr_t)dlPtr->data[i];
    }
    poolPtr->rate.currentRate = (int)totalRate;
    Ns_MutexUnlock(&poolPtr->rate.lock);

    *writerThreadCount = (int)dlPtr->size;

    return (int)totalRate;
}

void
NsPoolAddBytesSent(ConnPool *poolPtr, Tcl_WideInt bytesSent)
{
    assert(bytesSent >= 0);

    if (likely(bytesSent > 0)) {
        (void)Ns_AtomicUint64FetchAddRelaxed(&poolPtr->rate.bytesSent, (uint64_t)bytesSent);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * LogConnThreadCreate --
 *
 *      Log connection-thread creation at Notice severity after a free
 *      thread slot has been claimed and before starting the new thread.
 *      Identifies the server, pool, caller, creation reason, and whether
 *      another thread was being created at the decision point.
 *
 *      logPtr contains the decision context. Its current and waiting
 *      counters were captured under wqueue.lock and threads.lock before
 *      reserving the additional thread. They describe the decision
 *      state, not necessarily the state when this message is emitted.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Emits a diagnostic when Notice logging is enabled. Does not
 *      acquire pool locks or modify pool state. The caller must release
 *      the pool locks before calling this function.
 *
 *----------------------------------------------------------------------
 */
static void
LogConnThreadCreate(const ConnPool *poolPtr,
                    const ConnThreadCreateLog *logPtr)
{
    const bool belowMinimum =
        (logPtr->reason & CONN_CREATE_BELOW_MINIMUM) != 0u;
    const bool aboveLowWatermark =
        (logPtr->reason & CONN_CREATE_ABOVE_LOW_WATERMARK) != 0u;
    const bool overlapping =
        (logPtr->reason & CONN_CREATE_OVERLAP_HIGH_WATERMARK) != 0u;
    const char *cause;

    if (belowMinimum && aboveLowWatermark) {
        cause = "below minimum and queued requests";
    } else if (belowMinimum) {
        cause = "below minimum";
    } else if (aboveLowWatermark) {
        cause = "queued requests";
    } else {
        cause = "unspecified reason";
    }

    Ns_Log(Notice,
           "[server %s pool %s] creating connection thread: %s "
           "(current %d, waiting %d)%s%s [%s]",
           poolPtr->servPtr->server,
           *poolPtr->pool != '\0' ? poolPtr->pool : "default",
           cause,
           logPtr->current,
           logPtr->waiting,
           overlapping ? "; another thread is still starting" : "",
           STREQ(logPtr->dispatch, "idle-thread")
           ? "; request assigned to idle thread" : "",
           logPtr->caller);
}

/*
 *----------------------------------------------------------------------
 *
 * ReserveConnThread --
 *
 *      Determine whether the pool should create an additional connection
 *      thread. Creation is requested when the current thread count is
 *      below the minimum or the waiting queue exceeds the low watermark,
 *      subject to the maximum. During shutdown only a dispatcher that
 *      already admitted work may replace the last worker to drain it.
 *
 *      Thread creation is normally serialized within the pool. When the
 *      waiting queue exceeds the high watermark, another creation may
 *      proceed while a previous creation is still in progress.
 *
 *      The caller must hold threads.lock across the decision and reservation
 *      so competing dispatchers and NsWaitServer see the updated count.
 *
 * Results:
 *      NS_TRUE if the caller must call CreateConnThread after unlocking.
 *
 * Side effects:
 *      Record the decision and count the starting worker on success.
 *
 *----------------------------------------------------------------------
 */
static bool
ReserveConnThread(ConnPool *poolPtr, ConnThreadCreateLog *logPtr, bool admitted)
{
    bool wantCreate = NS_FALSE;
    int  waiting;

    NS_NONNULL_ASSERT(poolPtr != NULL);
    NS_NONNULL_ASSERT(logPtr != NULL);

    waiting = (int)Ns_AtomicUint32LoadRelaxed(&poolPtr->wqueue.wait.num);
    logPtr->reason = 0u;

    /*
     * Create an additional connection thread when:
     *
     * - the current thread count is below the minimum, or the waiting
     *   request count exceeds the low watermark;
     *
     * - AND no thread creation is in progress for this pool, unless
     *   the waiting request count exceeds the high watermark;
     *
     * - AND the current thread count is below the maximum;
     *
     * - AND shutdown has not started, except to drain admitted work.
     */
    if ((poolPtr->threads.creating == 0
         || waiting > poolPtr->wqueue.highwatermark)
        && (poolPtr->threads.current < poolPtr->threads.min
            || waiting > poolPtr->wqueue.lowwatermark)
        && poolPtr->threads.current < poolPtr->threads.max) {

        /*
         * The last worker may have left before this request was queued,
         * and shutdown may have started between publication and reservation.
         * NsWaitServer cannot finish while the admitted queue is nonempty.
         */
        wantCreate = ((admitted && waiting > 0 && poolPtr->threads.current == 0)
                      || Ns_AtomicUint32LoadAcquire(&poolPtr->servPtr->pools.shutdown) == 0u);

        if (wantCreate) {
            if (poolPtr->threads.current < poolPtr->threads.min) {
                logPtr->reason |= CONN_CREATE_BELOW_MINIMUM;
            }
            if (waiting > poolPtr->wqueue.lowwatermark) {
                logPtr->reason |= CONN_CREATE_ABOVE_LOW_WATERMARK;
            }
            if (poolPtr->threads.creating != 0) {
                logPtr->reason |= CONN_CREATE_OVERLAP_HIGH_WATERMARK;
            }
            logPtr->waiting = waiting;
            logPtr->current = poolPtr->threads.current++;
            poolPtr->threads.creating++;
        }
    }

    return wantCreate;
}


/*
 *----------------------------------------------------------------------
 *
 * NsEnsureRunningConnectionThreads --
 *
 *      Ensure that there are the right number if connection threads
 *      running. The function computes for the provided pool or for
 *      the default pool of the server the number of missing threads
 *      and creates a single connection thread when needed. This
 *      function is typically called from the driver.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Potentially, a created connection thread.
 *
 *----------------------------------------------------------------------
 */

void
NsEnsureRunningConnectionThreads(const NsServer *servPtr, ConnPool *poolPtr) {
    bool                create;
    ConnThreadCreateLog createLog = {
        .caller = "NsEnsureRunningConnectionThreads",
        .dispatch = "pool-check"
    };

    NS_NONNULL_ASSERT(servPtr != NULL);

    if (poolPtr == NULL) {
        /*
         * Use the default pool for the time being, if no pool was
         * provided
         */
        poolPtr = servPtr->pools.defaultPtr;
    }

    Ns_MutexLock(&poolPtr->threads.lock);
    create = ReserveConnThread(poolPtr, &createLog, NS_FALSE);
    Ns_MutexUnlock(&poolPtr->threads.lock);

    if (create) {
        CreateConnThread(poolPtr, &createLog);
    }
}


/*
 *----------------------------------------------------------------------
 *
 * NsQueueConn --
 *
 *      Assign a parsed socket request to the appropriate connection pool.
 *
 *      The function first determines the target connection pool from the
 *      request method and URL, falling back to the server's default pool when
 *      no URL-specific pool is configured.  It then tries to obtain a Conn
 *      structure from the pool's free list.  When a Conn is available, the
 *      socket state is transferred into it and the request is either assigned
 *      directly to an idle connection thread or appended to the pool's waiting
 *      queue.
 *
 *      When no free Conn structure is available, the pool has reached its
 *      maxconnections limit.  If rejectoverrun is enabled for the pool, this
 *      condition rejects the request and the pool's waiting queue is therefore
 *      effectively bounded by maxconnections.  If rejectoverrun is disabled,
 *      the socket remains owned by the driver and queueing is retried later;
 *      in this case the driver's queue management, including maxqueuesize,
 *      controls how many requests may wait for another queueing attempt.
 *
 * Results:
 *      NS_OK when ownership of the socket request was transferred to the
 *      connection pool.  NS_TIMEOUT when the socket remains owned by the
 *      driver and queueing should be retried later.  NS_ERROR when queueing
 *      failed and the request should be rejected.
 *
 * Side effects:
 *      May set sockPtr->poolPtr, allocate a Conn from the pool free list,
 *      transfer socket-owned fields into the Conn, append the Conn to the
 *      pool waiting queue, signal an idle connection thread, create an
 *      additional connection thread, update pool statistics, and log pool
 *      overrun notices.
 *
 *----------------------------------------------------------------------
 */
Ns_ReturnCode
NsQueueConn(Sock *sockPtr, const Ns_Time *nowPtr)
{
    ConnThreadArg *argPtr = NULL;
    NsServer      *servPtr;
    ConnPool      *poolPtr = NULL;
    Conn          *connPtr = NULL;
    bool           create = NS_FALSE;
    int            queued = NS_OK;
    Ns_Time        now;
    ConnThreadCreateLog createLog = {
        .caller = "NsQueueConn"
    };

    NS_NONNULL_ASSERT(sockPtr != NULL);
    assert(sockPtr->drvPtr != NULL);

    if (nowPtr == NULL) {
        Ns_GetTime(&now);
        nowPtr = &now;
    }
    (void)Ns_AtomicUint64FetchAddRelaxed(&sockPtr->drvPtr->stats.received, 1u);
    servPtr = sockPtr->servPtr;

    /*
     * Perform no queuing on shutdown.
     */
    if (unlikely(Ns_AtomicUint32LoadAcquire(&servPtr->pools.shutdown) != 0u)) {
        return NS_ERROR;
    }

    /*
     * Select connection pool. For non-HTTP drivers, the request.method
     * won't be provided.
     */
    if ((sockPtr->poolPtr == NULL)
        && (sockPtr->reqPtr != NULL)
        && (sockPtr->reqPtr->request.method != NULL)) {
        NsUrlSpaceContext ctx;

        NsUrlSpaceContextInit(&ctx, sockPtr, sockPtr->reqPtr->headers);
        poolPtr = Ns_UrlSpecificGet((Ns_Server*)servPtr,
                                    sockPtr->reqPtr->request.method,
                                    sockPtr->reqPtr->request.url,
                                    poolid, 0u, NS_URLSPACE_DEFAULT,
                                    NULL,
                                    NsUrlSpaceContextFilterEval, &ctx);
        sockPtr->poolPtr = poolPtr;

    } else if (sockPtr->poolPtr != NULL) {
        poolPtr = sockPtr->poolPtr;
        Ns_Log(Debug , "NsQueueConn: URL <%s> was already assigned to pool <%s>",
               sockPtr->reqPtr->request.url, poolPtr->pool);
    }
    if (poolPtr == NULL) {
        poolPtr = servPtr->pools.defaultPtr;
    }

    /*
     * Retain the selected pool across NS_TIMEOUT retries. RequestFree()
     * clears this request-specific assignment before a persistent socket
     * is reused for another request.
     */
    sockPtr->poolPtr = poolPtr;

   /*
    * We know the pool. Try to add connection into the queue of this pool
    * (either into a free slot or into its waiting list, or, when everything
    * fails signal an error or timeout (for retry attempts) to the caller.
    */
    Ns_MutexLock(&poolPtr->wqueue.lock);
    if (poolPtr->wqueue.freePtr != NULL) {
        connPtr = poolPtr->wqueue.freePtr;
        poolPtr->wqueue.freePtr = connPtr->nextPtr;
        connPtr->nextPtr = NULL;
    }
    Ns_MutexUnlock(&poolPtr->wqueue.lock);

    if (likely(connPtr != NULL)) {
        const unsigned int deliveryFlag = sockPtr->flags & NS_CONN_DELIVERY_TRACKED;

        /*
         * We have got a free connPtr from the pool. Initialize the
         * connPtr and copy flags from the socket.
         */

        /* ConnThreadQueuePrint(poolPtr, "driver");*/

        Ns_MutexLock(&servPtr->pools.lock);
        connPtr->id = servPtr->pools.nextconnid++;
        Ns_MutexUnlock(&servPtr->pools.lock);

        connPtr->requestQueueTime     = *nowPtr;
        connPtr->sockPtr              = sockPtr;
        connPtr->drvPtr               = sockPtr->drvPtr;
        connPtr->poolPtr              = poolPtr;
        connPtr->server               = servPtr->server;
        /*
         * sockPtr->location is always a mallocated string provided by the
         * driver, no need to strncopy it here.
         */
        connPtr->location             = sockPtr->location;
        connPtr->flags                = (sockPtr->flags & ~NS_CONN_DELIVERY_TRACKED);
        Ns_AtomicUint32StoreRelaxed(&connPtr->state, (uint32_t)NS_CONN_STATE_PREPARING);

        if ((sockPtr->drvPtr->opts & NS_DRIVER_ASYNC) == 0u) {
            connPtr->acceptTime       = *nowPtr;
        } else {
            connPtr->acceptTime       = sockPtr->acceptTime;
        }
        connPtr->rateLimit            = poolPtr->rate.defaultConnectionLimit;

        /*
         * Log diagnostics before taking the handoff mutex. The driver
         * still owns the request until the final admission check.
         */
        if (sockPtr->reqPtr != NULL) {
            const Request *reqPtr = sockPtr->reqPtr;

            if (unlikely(reqPtr->overlongLineLength != 0u
                         || (connPtr->flags & NS_CONN_ENTITYTOOLARGE) != 0u)) {
                Tcl_DString limits;
                char peer[NS_IPADDR_SIZE];

                Tcl_DStringInit(&limits);
                NsDriverAppendRequestLimitDiagnostic(&limits, sockPtr, connPtr->flags);
                (void)ns_inet_ntop((struct sockaddr *)&sockPtr->sa, peer, sizeof(peer));
                Ns_Log(Warning, "%s from peer %s%s", limits.string, peer,
                       reqPtr->preHttp10 ? " [pre-HTTP/1.0]" : "");
                Tcl_DStringFree(&limits);
            } else if (reqPtr->preHttp10) {
                Ns_Log(Notice, "pre-HTTP/1.0 request <%s>", reqPtr->request.line);
            }
        }

        /*
         * Hold the handoff mutex until the request is assigned to an idle
         * thread or published on wqueue. Workers hold this same mutex from
         * checking wqueue through publishing themselves as idle. Lock order
         * when both are needed is tqueue.lock, then wqueue.lock.
         */
        Ns_MutexLock(&poolPtr->tqueue.lock);

        /*
         * Shutdown may have started while preparing the connection.
         * Serialize admission with WakeupConnThreads and leave the socket
         * intact for the caller on rejection.
         */
        if (unlikely(Ns_AtomicUint32LoadAcquire(&servPtr->pools.shutdown) != 0u)) {
            queued = NS_ERROR;
        } else if (poolPtr->tqueue.nextPtr == NULL) {
            /*
             * A departing worker releases its slot only after joining its
             * predecessor. If every slot is in that interval, leave ownership
             * with the driver for retry. A free slot or a live worker suffices.
             */
            int i;

            for (i = 0; i < poolPtr->wqueue.maxconns; ++i) {
                if (Ns_AtomicUint32LoadAcquire(&poolPtr->tqueue.args[i].state) != connThread_dead) {
                    break;
                }
            }
            if (unlikely(i == poolPtr->wqueue.maxconns)) {
                queued = NS_TIMEOUT;
            }
        }
        if (unlikely(queued != NS_OK)) {
            Ns_MutexUnlock(&poolPtr->tqueue.lock);
            connPtr->sockPtr = NULL;
            connPtr->location = NULL;
            Ns_MutexLock(&poolPtr->wqueue.lock);
            connPtr->nextPtr = poolPtr->wqueue.freePtr;
            poolPtr->wqueue.freePtr = connPtr;
            Ns_MutexUnlock(&poolPtr->wqueue.lock);
            return queued;
        }

        /*
         * Reset members of sockPtr, which have been passed to connPtr.
         */
        sockPtr->acceptTime.sec       = 0;
        sockPtr->location             = NULL;

        if ((sockPtr->drvPtr->opts & NS_DRIVER_QUIC) != 0u) {
            sockPtr->flags = deliveryFlag;
        } else {
            assert(deliveryFlag == 0u);
            sockPtr->flags = 0u;
        }

        argPtr = poolPtr->tqueue.nextPtr;
        if (argPtr != NULL) {

            assert(Ns_AtomicUint32LoadRelaxed(&argPtr->state)== connThread_idle);
            assert(argPtr->connPtr == NULL);

            poolPtr->tqueue.nextPtr = argPtr->nextPtr;
            argPtr->nextPtr = NULL;
            argPtr->connPtr = connPtr;
            Ns_DListAppend(&connPtr->poolPtr->inuse, connPtr);
            Ns_AtomicUint32StoreRelease(&argPtr->state, (uint32_t)connThread_assigned);
        } else {
            /*
             * There is no connection thread ready, so we add the
             * connection to the waiting queue.
             */
            uint32_t depth;

            Ns_AtomicUint32StoreRelease(&connPtr->state, (uint32_t)NS_CONN_STATE_QUEUED);

            Ns_MutexLock(&poolPtr->wqueue.lock);
            if (poolPtr->wqueue.wait.firstPtr == NULL) {
                poolPtr->wqueue.wait.firstPtr = connPtr;
            } else {
                poolPtr->wqueue.wait.lastPtr->nextPtr = connPtr;
            }
            poolPtr->wqueue.wait.lastPtr = connPtr;
            depth = Ns_AtomicUint32FetchAddRelaxed(&poolPtr->wqueue.wait.num, 1u) + 1u;
            if (depth > poolPtr->wqueue.wait.peak) {
                poolPtr->wqueue.wait.peak = depth;
            }
            Ns_MutexUnlock(&poolPtr->wqueue.lock);
        }
        Ns_MutexUnlock(&poolPtr->tqueue.lock);

        Ns_MutexLock(&poolPtr->threads.lock);
        poolPtr->stats.processed++;
        if (argPtr == NULL) {
            poolPtr->stats.queued++;
        }
        create = ReserveConnThread(poolPtr, &createLog, argPtr == NULL);
        Ns_MutexUnlock(&poolPtr->threads.lock);
    }

    if (unlikely(connPtr == NULL)) {
        /*
         * The connection thread pool queue is full.  We can either keep the
         * sockPtr in a waiting state, or we can reject the queue overrun with
         * a 503 - depending on the configuration.
         */
        queued = NS_TIMEOUT;
        create = NS_FALSE;

        if ((sockPtr->flags & NS_CONN_SOCK_WAITING) == 0u) {
            bool     logFullNotice = NS_FALSE;
            uint64_t suppressed = 0u;
            int      waiting;

            /*
             * The flag NS_CONN_SOCK_WAITING is just used to avoid reporting
             * the same request multiple times as unsuccessful queueing
             * attempts (when rejectoverrun is false).
             */
            sockPtr->flags |= NS_CONN_SOCK_WAITING;

            Ns_MutexLock(&poolPtr->wqueue.lock);
            waiting = (int)Ns_AtomicUint32LoadRelaxed(&poolPtr->wqueue.wait.num);

            if (poolPtr->wqueue.fullNoticeTime.sec == 0) {
                /*
                 * Always log the first event.
                 */
                logFullNotice = NS_TRUE;
            } else {
                Ns_Time  diff;

                Ns_DiffTime(nowPtr, &poolPtr->wqueue.fullNoticeTime, &diff);
                if (diff.sec >= NS_POOL_FULL_NOTICE_INTERVAL_SEC) {
                    logFullNotice = NS_TRUE;
                }
            }

            if (logFullNotice) {
                logFullNotice = NS_TRUE;
                suppressed = poolPtr->wqueue.fullNoticeSuppressed;
                poolPtr->wqueue.fullNoticeSuppressed = 0u;
                poolPtr->wqueue.fullNoticeTime = *nowPtr;
                if (poolPtr->wqueue.fullTimingEnabled) {
                    poolPtr->wqueue.fullTimingStartUs = PoolFullTimingNow();
                    poolPtr->wqueue.fullTimingCount = 0u;
                }
                if (poolPtr->wqueue.fullCaptureEnabled) {
                    if (poolPtr->wqueue.fullCaptureTime.sec == 0) {
                        poolPtr->wqueue.fullCaptureTime = *nowPtr;
                        poolPtr->wqueue.fullCaptureWaiting = waiting;
                        poolPtr->wqueue.fullCaptureSuppressed = suppressed;
                    } else {
                        poolPtr->wqueue.fullCaptureSkipped++;
                    }
                }
            } else {
                poolPtr->wqueue.fullNoticeSuppressed++;
            }
            Ns_MutexUnlock(&poolPtr->wqueue.lock);

            if (logFullNotice) {
                int idle, current;
                const Ns_LogSeverity severity = poolPtr->wqueue.rejectoverrun ? Notice : Warning;

                Ns_MutexLock(&poolPtr->threads.lock);
                idle = poolPtr->threads.idle;
                current = poolPtr->threads.current;
                Ns_MutexUnlock(&poolPtr->threads.lock);

                if (suppressed > 0u) {
                    Ns_Log(severity,
                           "[%s pool %s] All available connections are used, waiting %d idle %d current %d"
                           ", suppressed %" PRIu64 " repeated pool-full events since last report",
                           poolPtr->servPtr->server,
                           NsPoolName(poolPtr->pool),
                           waiting,
                           idle,
                           current,
                           suppressed);
                } else {
                    Ns_Log(severity,
                           "[%s pool %s] All available connections are used, waiting %d idle %d current %d",
                           poolPtr->servPtr->server,
                           NsPoolName(poolPtr->pool),
                           waiting,
                           idle,
                           current);
                }
            }

            if (poolPtr->wqueue.rejectoverrun) {
                /*
                 * In this case, the waiting queue is implicitly bounded by
                 * the pool's maxconnections/free-Conn list, not by a separate
                 * queue-length variable.
                 */
                Ns_MutexLock(&poolPtr->threads.lock);
                poolPtr->stats.dropped++;
                Ns_MutexUnlock(&poolPtr->threads.lock);
                queued = NS_ERROR;
            }
        }

    } else if (argPtr != NULL) {
        /*
         * We have a connection thread ready.
         *
         * Perform lock just in the debugging case to avoid race condition.
         */
        if (Ns_LogSeverityEnabled(Debug)) {
            int idle;

            Ns_MutexLock(&poolPtr->threads.lock);
            idle = poolPtr->threads.idle;
            Ns_MutexUnlock(&poolPtr->threads.lock);

            Ns_Log(Debug, "[%d] dequeue thread connPtr %p idle %d state %d create %d",
                   ThreadNr(poolPtr, argPtr), (void *)connPtr, idle,
                   Ns_AtomicUint32LoadRelaxed(&argPtr->state), (int)create);
        }

        /*
         * Signal the associated thread to start with this request.
         */
        Ns_MutexLock(&argPtr->lock);
        Ns_CondSignal(&argPtr->cond);
        Ns_MutexUnlock(&argPtr->lock);

    } else {
        if (Ns_LogSeverityEnabled(Debug)) {
            Ns_Log(Debug, "add waiting connPtr %p => waiting %d create %d",
                   (void *)connPtr,
                   (int)Ns_AtomicUint32LoadRelaxed(&poolPtr->wqueue.wait.num),
                   (int)create);
        }
    }

    if (create) {
        createLog.dispatch = argPtr != NULL ? "idle-thread" : "waiting-queue";

        CreateConnThread(poolPtr, &createLog);
    }

    return queued;
}

/*
 *----------------------------------------------------------------------
 *
 * WalkCallback --
 *
 *    Callback for Ns_UrlSpecificWalk() used in "ns_server map".  Currently a
 *    placeholder, might output useful information in the future.
 *
 * Results:
 *    None.
 *
 * Side effects:
 *    None
 *
 *----------------------------------------------------------------------
 */
static void
WalkCallback(Tcl_DString *dsPtr, void *arg)
{
    const ConnPool *poolPtr = arg;
    Tcl_DStringAppendElement(dsPtr, poolPtr->pool);
}



/*
 *----------------------------------------------------------------------
 *
 * SetPoolAttribute --
 *
 *    Helper function to factor out common code when modifying integer
 *    attributes in the pools structure.
 *
 * Results:
 *    Tcl result.
 *
 * Side effects:
 *    Sets interp result.
 *
 *----------------------------------------------------------------------
 */
static int
SetPoolAttribute(Tcl_Interp *interp, TCL_SIZE_T nargs, ConnPool *poolPtr, int *valuePtr, int value) {

    Ns_MutexLock(&poolPtr->threads.lock);
    if (nargs == 1) {
        /* The other limit may have changed while Tcl parsed the argument. */
        if ((valuePtr == &poolPtr->threads.max && value < poolPtr->threads.min)
            || (valuePtr == &poolPtr->threads.min && value > poolPtr->threads.max)) {
            Ns_MutexUnlock(&poolPtr->threads.lock);
            Tcl_SetObjResult(interp, Tcl_NewStringObj("minthreads exceeds maxthreads", TCL_INDEX_NONE));
            return TCL_ERROR;
        }
        *valuePtr = value;
    } else {
        assert(nargs == 0);
        value = *valuePtr;
    }
    Ns_MutexUnlock(&poolPtr->threads.lock);

    Tcl_SetObjResult(interp, Tcl_NewIntObj(value));
    return TCL_OK;
}


/*
 *----------------------------------------------------------------------
 *
 * ServerMaxThreadsObjCmd, subcommand of NsTclServerObjCmd --
 *
 *    Implements "ns_server ... maxthreads ...".
 *
 * Results:
 *    Tcl result.
 *
 * Side effects:
 *    Might update maxthreads setting of a pool
 *
 *----------------------------------------------------------------------
 */

static int
ServerMaxThreadsObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                       ConnPool *poolPtr, TCL_SIZE_T nargs)
{
    int               result = TCL_OK, value = 0;
    Ns_ObjvValueRange range = {1, poolPtr->wqueue.maxconns};
    Ns_ObjvSpec       args[] = {
        {"?value",   Ns_ObjvInt, &value, &range},
        {NULL, NULL, NULL, NULL}
    };

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(objv != NULL);
    NS_NONNULL_ASSERT(poolPtr != NULL);

    Ns_MutexLock(&poolPtr->threads.lock);
    range.minValue = poolPtr->threads.min;
    Ns_MutexUnlock(&poolPtr->threads.lock);

    if (Ns_ParseObjv(NULL, args, interp, objc-nargs, objc, objv) != NS_OK) {
        result = TCL_ERROR;
    } else {
        result = SetPoolAttribute(interp, nargs, poolPtr, &poolPtr->threads.max, value);
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * ServerMinThreadsObjCmd, subcommand of NsTclServerObjCmd --
 *
 *    Implements "ns_server ... minthreads ...".
 *
 * Results:
 *    Tcl result.
 *
 * Side effects:
 *    Might update minthreads setting of a pool
 *
 *----------------------------------------------------------------------
 */
static int
ServerMinThreadsObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                       ConnPool *poolPtr, TCL_SIZE_T nargs)
{
    int               result = TCL_OK, value = 0;
    Ns_ObjvValueRange range = {1, 0};
    Ns_ObjvSpec       args[] = {
        {"?value", Ns_ObjvInt, &value, &range},
        {NULL, NULL, NULL, NULL}
    };

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(objv != NULL);
    NS_NONNULL_ASSERT(poolPtr != NULL);

    Ns_MutexLock(&poolPtr->threads.lock);
    range.maxValue = poolPtr->threads.max;
    Ns_MutexUnlock(&poolPtr->threads.lock);

    if (Ns_ParseObjv(NULL, args, interp, objc-nargs, objc, objv) != NS_OK) {
        result = TCL_ERROR;
    } else {
        result = SetPoolAttribute(interp, nargs, poolPtr, &poolPtr->threads.min, value);
    }
    return result;
}

static int
ServerPoolRateLimitObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                       ConnPool *poolPtr, TCL_SIZE_T nargs)
{
    int               result = TCL_OK, value = 0;
    Ns_ObjvValueRange range = {0, INT_MAX};
    Ns_ObjvSpec       args[] = {
        {"?value", Ns_ObjvInt, &value, &range},
        {NULL, NULL, NULL, NULL}
    };

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(objv != NULL);
    NS_NONNULL_ASSERT(poolPtr != NULL);

    if (Ns_ParseObjv(NULL, args, interp, objc-nargs, objc, objv) != NS_OK) {
        result = TCL_ERROR;
    } else {
        if (nargs == 1) {
            Ns_MutexLock(&poolPtr->threads.lock);
            poolPtr->rate.poolLimit = value;
            Ns_MutexUnlock(&poolPtr->threads.lock);

            if (value > 0) {
                Ns_AtomicUint32StoreRelease(&NsWriterBandwidthManagement, 1u);
            }
        }

        Tcl_SetObjResult(interp, Tcl_NewIntObj(poolPtr->rate.poolLimit));
    }
    return result;
}
static int
ServerConnectionRateLimitObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                                ConnPool *poolPtr, TCL_SIZE_T nargs)
{
    int               result = TCL_OK, value = 0;
    Ns_ObjvValueRange range = {0, INT_MAX};
    Ns_ObjvSpec       args[] = {
        {"?value", Ns_ObjvInt, &value, &range},
        {NULL, NULL, NULL, NULL}
    };

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(objv != NULL);
    NS_NONNULL_ASSERT(poolPtr != NULL);

    if (Ns_ParseObjv(NULL, args, interp, objc-nargs, objc, objv) != NS_OK) {
        result = TCL_ERROR;
    } else {
        result = SetPoolAttribute(interp, nargs, poolPtr, &poolPtr->rate.defaultConnectionLimit, value);
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * MapspecParse --
 *
 *      Check, if the mapspec Tcl_Obj in the first argument is of the right
 *      syntax and return its components as strings. Note that the lifetime of
 *      the returned strings depends on the lifetime of the first argument.
 *
 * Results:
 *      Ns_ReturnCode NS_OK or NS_ERROR;
 *
 * Side effects:
 *      None
 *
 *----------------------------------------------------------------------
 */

static Ns_ReturnCode
MapspecParse(Tcl_Interp *interp, Tcl_Obj *mapspecObj, char **method, char **url,
             NsUrlSpaceContextSpec **specPtr) {
    Ns_ReturnCode status = NS_ERROR;
    TCL_SIZE_T    oc;
    Tcl_Obj     **ov;

    NS_NONNULL_ASSERT(mapspecObj != NULL);
    NS_NONNULL_ASSERT(method != NULL);
    NS_NONNULL_ASSERT(url != NULL);
    NS_NONNULL_ASSERT(specPtr != NULL);

    if (Tcl_ListObjGetElements(NULL, mapspecObj, &oc, &ov) == TCL_OK) {
        if (oc == 2 || oc == 3) {
            const char *errorMsg;

            if (!Ns_PlainUrlPath(Tcl_GetString(ov[1]), &errorMsg)) {
                status = NS_ERROR;
            } else {
                status = NS_OK;
                *method = Tcl_GetString(ov[0]);
                *url = Tcl_GetString(ov[1]);
                if (oc == 3) {
                    *specPtr = NsObjToUrlSpaceContextSpec(interp, ov[2]);
                    if (*specPtr == NULL) {
                        status = NS_ERROR;
                    }
                } else {
                    *specPtr = NULL;
                }
            }
        }
    }
    if (unlikely(status == NS_ERROR) && interp != NULL) {
        Ns_TclPrintfResult(interp,
                           "invalid mapspec '%s'; must be 2- or 3-element list "
                           "containing HTTP method, plain URL path, and optionally a filtercontext",
                           Tcl_GetString(mapspecObj));
    }

    return status;
}


/*
 *----------------------------------------------------------------------
 *
 * ServerMapObjCmd, subcommand of NsTclServerObjCmd --
 *
 *    Implements "ns_server ... map ...".
 *
 * Results:
 *    Tcl result.
 *
 * Side effects:
 *    Map method + URL to specified pool
 *
 *----------------------------------------------------------------------
 */
static int
ServerMapObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                NsServer  *servPtr, ConnPool *poolPtr, TCL_SIZE_T nargs)
{
    int             result = TCL_OK, noinherit = 0;
    Tcl_Obj        *mapspecObj = NULL;
    Ns_ObjvSpec     lopts[] = {
        {"-noinherit", Ns_ObjvBool,   &noinherit, INT2PTR(NS_TRUE)},
        {NULL, NULL, NULL, NULL}
    };
    Ns_ObjvSpec args[] = {
        {"?mapspec",   Ns_ObjvObj, &mapspecObj, NULL},
        {NULL, NULL, NULL, NULL}
    };

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(objv != NULL);
    NS_NONNULL_ASSERT(servPtr != NULL);
    NS_NONNULL_ASSERT(poolPtr != NULL);

    if (Ns_ParseObjv(lopts, args, interp, objc-nargs, objc, objv) != NS_OK) {
        result = TCL_ERROR;
    } else if (mapspecObj != NULL) {
        char *method, *url;
        NsUrlSpaceContextSpec *specPtr = NULL;

        if (MapspecParse(interp, mapspecObj, &method, &url, &specPtr) != NS_OK) {
            result = TCL_ERROR;
        } else {
            unsigned int flags = 0u;
            Tcl_DString ds;

            if (noinherit != 0) {
                flags |= NS_OP_NOINHERIT;
            }

            Ns_MutexLock(&servPtr->urlspace.lock);
            Ns_UrlSpecificSet2(servPtr->server, method, url, poolid, poolPtr, flags, NULL, specPtr);
            Ns_MutexUnlock(&servPtr->urlspace.lock);

            Tcl_DStringInit(&ds);
            Ns_Log(Notice, "pool[%s]: mapped %s %s%s -> %s",
                   servPtr->server, method, url,
                   (specPtr == NULL ? "" : NsUrlSpaceContextSpecAppend(&ds, specPtr)),
                   poolPtr->pool);
            Tcl_DStringFree(&ds);
        }

    } else {
        Tcl_DString  ds, *dsPtr = &ds;
        Tcl_Obj    **ov, *fullListObj;
        TCL_SIZE_T   oc;

        /*
         * Return the current mappings just in the case, when the map
         * operation was called without the optional argument.
         */
        Tcl_DStringInit(dsPtr);

        Ns_MutexLock(&servPtr->urlspace.lock);
        Ns_UrlSpecificWalk(poolid, servPtr->server, WalkCallback, dsPtr);
        Ns_MutexUnlock(&servPtr->urlspace.lock);

        /*
         * Convert the Tcl_Dstring into a list, and filter the elements
         * from different pools.
         */
        fullListObj = Tcl_NewStringObj(dsPtr->string, dsPtr->length);
        Tcl_IncrRefCount(fullListObj);

        result = Tcl_ListObjGetElements(interp, fullListObj, &oc, &ov);
        if (result == TCL_OK) {
            Tcl_Obj *resultObj;
            TCL_SIZE_T i;

            /*
             * The result should be always a proper list, so the potential
             * error should not occur.
             */
            resultObj = Tcl_NewListObj(0, NULL);

            for (i = 0; i < oc; i++) {
                Tcl_Obj   *elemObj = ov[i];
                TCL_SIZE_T length;

                /*
                 * Get the last element, which is the pool, and compare it
                 * with the current pool name.
                 */
                result = Tcl_ListObjLength(interp, elemObj, &length);
                if (result == TCL_OK) {
                    Tcl_Obj *lastSubElem;

                    result = Tcl_ListObjIndex(interp, elemObj, length-1, &lastSubElem);
                    if (result == TCL_OK) {
                        const char *pool = Tcl_GetString(lastSubElem);

                        if (!STREQ(poolPtr->pool, pool)) {
                            continue;
                        }
                    }
                }
                /*
                 * The element is from the current pool. Remove the last
                 * element (poolname) from the list...
                 */
                if (result == TCL_OK) {
                    result = Tcl_ListObjReplace(interp, elemObj, length-1, 1, 0, NULL);
                }
                /*
                 * ... and append the element.
                 */
                if (result == TCL_OK) {
                    Tcl_ListObjAppendElement(interp, resultObj, elemObj);
                } else {
                    break;
                }
            }
            if (result == TCL_OK) {
                Tcl_SetObjResult(interp, resultObj);
            } else {
                Ns_TclPrintfResult(interp, "invalid result from mapped URLs");
            }
        }
        Tcl_DecrRefCount(fullListObj);
        Tcl_DStringFree(dsPtr);

    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * ServerMappedObjCmd, subcommand of NsTclServerObjCmd --
 *
 *    Implements "ns_server ... mapped". An explicit -context set supplies
 *    request headers and optionally x-ns-ip for both pool and handler lookup.
 *    Without -context, retain the context-free lookup behavior.
 *
 * Results:
 *    Tcl result.
 *
 * Side effects:
 *    None
 *
 *----------------------------------------------------------------------
 */
static int
ServerMappedObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                  NsServer *servPtr, TCL_SIZE_T nargs)
{
    int          result = TCL_OK, noinherit = 0, exact = 0, all = 0;
    Tcl_Obj     *mapspecObj = NULL;
    Ns_Set      *context = NULL;
    char        *method, *url;
    NsUrlSpaceContextSpec *specPtr;
    Ns_ObjvSpec  lopts[] = {
        {"-all",       Ns_ObjvBool,   &all,       INT2PTR(NS_TRUE)},
        {"-context",   Ns_ObjvSet,    &context,   NULL},
        {"-exact",     Ns_ObjvBool,   &exact,     INT2PTR(NS_TRUE)},
        {"-noinherit", Ns_ObjvBool,   &noinherit, INT2PTR(NS_TRUE)},
        {NULL, NULL, NULL, NULL}
    };
    Ns_ObjvSpec  args[] = {
        {"mapspec", Ns_ObjvObj, &mapspecObj, NULL},
        {NULL, NULL, NULL, NULL}
    };

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(objv != NULL);
    NS_NONNULL_ASSERT(servPtr != NULL);

    if (Ns_ParseObjv(lopts, args, interp, objc-nargs, objc, objv) != NS_OK) {
        result = TCL_ERROR;
    } else if (MapspecParse(interp, mapspecObj, &method, &url, &specPtr) != NS_OK) {
        result = TCL_ERROR;
    } else {
        unsigned int    flags = 0u;
        const ConnPool *mappedPoolPtr;
        Ns_UrlSpaceOp   op;
        NsUrlSpaceContext ctx, *ctxPtr = NULL;
        struct NS_SOCKADDR_STORAGE ip;
        Ns_Set         *contextCopy = NULL;

        if (context != NULL) {
            /* x-ns-ip is consumed by the converter; preserve the caller's set. */
            contextCopy = Ns_SetCopy(context);
            result = NsUrlSpaceContextFromSet(interp, &ctx, (struct sockaddr *)&ip, contextCopy);
            if (result != TCL_OK) {
                Ns_SetFree(contextCopy);
                return result;
            }
            ctxPtr = &ctx;
        }

        if (noinherit != 0) {
            flags |= NS_OP_NOINHERIT;
        }

        if (exact == (int)NS_TRUE) {
            op = NS_URLSPACE_EXACT;
        } else {
            op = NS_URLSPACE_DEFAULT;
        }

        Ns_MutexLock(&servPtr->urlspace.lock);
        mappedPoolPtr = (ConnPool *)Ns_UrlSpecificGet((Ns_Server*)servPtr,
                                                      method, url, poolid, flags, op,
                                                      NULL, NsUrlSpaceContextFilterEval, ctxPtr);
        Ns_MutexUnlock(&servPtr->urlspace.lock);
        if (mappedPoolPtr == NULL) {
            mappedPoolPtr = servPtr->pools.defaultPtr;
        }

        if (all) {
            Tcl_Obj     *dictObj = Tcl_NewDictObj();
            Ns_OpProc   *procPtr;
            Ns_Callback *deletePtr;
            void        *argPtr;
            unsigned int requestFlags;
            Tcl_DString  ds;

            Tcl_DStringInit(&ds);

            Tcl_DictObjPut(interp, dictObj, NsAtomObj(NS_ATOM_pool),
                           Tcl_NewStringObj(mappedPoolPtr->pool, TCL_INDEX_NONE));

            NsGetRequest2(servPtr, method, url, flags, op, NsUrlSpaceContextFilterEval, ctxPtr,
                          &procPtr, &deletePtr, &argPtr, &requestFlags);
            Ns_GetProcInfo(&ds, (ns_funcptr_t)procPtr, argPtr);

            Tcl_DictObjPut(interp, dictObj, NsAtomObj(NS_ATOM_handler),
                           Tcl_NewStringObj(ds.string, ds.length));
            Tcl_SetObjResult(interp, dictObj);
            Tcl_DStringFree(&ds);
        } else {
            Tcl_SetObjResult(interp, Tcl_NewStringObj(mappedPoolPtr->pool, TCL_INDEX_NONE));
        }
        if (contextCopy != NULL) {
            Ns_SetFree(contextCopy);
        }
    }

    return result;
}

static int
ServerModulesObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                  NsServer *servPtr, TCL_SIZE_T nargs)
{
    int          result = TCL_OK;

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(objv != NULL);
    NS_NONNULL_ASSERT(servPtr != NULL);

    if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) != NS_OK) {
        result = TCL_ERROR;
    } else {
        Tcl_SetObjResult(interp, NsGetLoadedModulesObj(servPtr));
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * ServerUnmapObjCmd, subcommand of NsTclServerObjCmd --
 *
 *    Implements "ns_server ... unmap ...".
 *
 * Results:
 *    Tcl result.
 *
 * Side effects:
 *    might unmap a method/url pair.
 *
 *----------------------------------------------------------------------
 */
static int
ServerUnmapObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                  NsServer *servPtr, TCL_SIZE_T nargs)
{
    int          result = TCL_OK, noinherit = 0;
    char        *method, *url;
    Tcl_Obj     *mapspecObj = NULL;
    NsUrlSpaceContextSpec *specPtr;
    Ns_ObjvSpec  lopts[] = {
        {"-noinherit", Ns_ObjvBool, &noinherit, INT2PTR(NS_TRUE)},
        {NULL, NULL, NULL, NULL}
    };
    Ns_ObjvSpec  args[] = {
        {"mapspec",   Ns_ObjvObj, &mapspecObj, NULL},
        {NULL, NULL, NULL, NULL}
    };

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(objv != NULL);
    NS_NONNULL_ASSERT(servPtr != NULL);

    if (Ns_ParseObjv(lopts, args, interp, objc-nargs, objc, objv) != NS_OK) {
        result = TCL_ERROR;
    } else if (MapspecParse(interp, mapspecObj, &method, &url, &specPtr) != NS_OK) {
        result = TCL_ERROR;
    } else {
        bool          success;
        unsigned int  flags = 0u;
        const void   *data;

        if (noinherit != 0) {
            flags |= NS_OP_NOINHERIT;
        }
        // TODO: for the time being
        flags |= NS_OP_ALLCONSTRAINTS;

        Ns_MutexLock(&servPtr->urlspace.lock);
        data = Ns_UrlSpecificDestroy(servPtr->server,  method, url, poolid, flags);
        Ns_MutexUnlock(&servPtr->urlspace.lock);

        success = (data != NULL);
        // TODO: data is no good indicator when (all) context constraints are deleted.
        //if (success) {
        //    Ns_Log(Notice, "pool[%s]: unmapped %s %s", servPtr->server, method, url);
        //} else {
        //    Ns_Log(Warning, "pool[%s]: could not unmap %s %s", servPtr->server, method, url);
        //}
        Tcl_SetObjResult(interp, Tcl_NewBooleanObj(success));
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * ServerListActive, ServerListQueued --
 *
 *    Backend for the "ns_server ... active ..." and
 *    the "ns_server ... queued ..." commands.
 *
 * Results:
 *    void
 *
 * Side effects:
 *    Appends list data about active/queued connections to the Tcl_DString
 *    provided in the first argument.
 *
 *----------------------------------------------------------------------
 */
static void
ServerListActive(Tcl_DString *dsPtr, ConnPool *poolPtr, bool checkforproxy, bool logidentifier, bool timings)
{
    size_t i;

    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(poolPtr != NULL);

    Ns_MutexLock(&poolPtr->tqueue.lock);
    for (i = 0u; i < poolPtr->inuse.size; i++) {
        Conn *connPtr = poolPtr->inuse.data[i];
        uint32_t stateValue = Ns_AtomicUint32LoadAcquire(&connPtr->state);
        if ((NsConnState)stateValue == NS_CONN_STATE_RUNNING) {
            AppendConnList(dsPtr, connPtr, NS_CONN_STATE_RUNNING,
                           checkforproxy, logidentifier, timings);
        }
    }
    Ns_MutexUnlock(&poolPtr->tqueue.lock);
}

static void
ServerListQueued(Tcl_DString *dsPtr, ConnPool *poolPtr)
{
    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(poolPtr != NULL);

    Ns_MutexLock(&poolPtr->wqueue.lock);
    AppendConnList(dsPtr, poolPtr->wqueue.wait.firstPtr, NS_CONN_STATE_QUEUED, NS_FALSE, NS_FALSE, NS_FALSE);
    Ns_MutexUnlock(&poolPtr->wqueue.lock);
}


/*
 *----------------------------------------------------------------------
 *
 * ServerListActiveCmd, ServerListAllCmd, ServerListQueuedCmd --
 *
 *    Stubs for the "ns_server ... active ...", "ns_server ... all ..."
 *    and the "ns_server ... queued ..." commands.
 *
 * Results:
 *    Tcl result.
 *
 * Side effects:
 *    None.
 *
 *----------------------------------------------------------------------
 */

static int
ServerListActiveCmd(Tcl_DString *dsPtr, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                 ConnPool *poolPtr, TCL_SIZE_T nargs)
{
    int         result = TCL_OK, checkforproxy = (int)NS_FALSE, logidentifier = 0, timings = 0;
    Ns_ObjvSpec opts[] = {
        {"-checkforproxy", Ns_ObjvBool, &checkforproxy, INT2PTR(NS_TRUE)},
        {"-logidentifier", Ns_ObjvBool, &logidentifier, INT2PTR(NS_TRUE)},
        {"-timings", Ns_ObjvBool, &timings, INT2PTR(NS_TRUE)},
        {NULL, NULL,  NULL, NULL}
    };

    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(objv != NULL);
    NS_NONNULL_ASSERT(poolPtr != NULL);

    if (Ns_ParseObjv(opts, NULL, interp, objc-nargs, objc, objv) != NS_OK) {
        result = TCL_ERROR;
    } else {
        ServerListActive(dsPtr, poolPtr, (bool)checkforproxy, (bool)logidentifier, (bool)timings);
    }
    return result;
}

static int
ServerListQueuedCmd(Tcl_DString *dsPtr, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                 ConnPool *poolPtr, TCL_SIZE_T nargs)
{
    int result = TCL_OK;

    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(objv != NULL);
    NS_NONNULL_ASSERT(poolPtr != NULL);

    if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) != NS_OK) {
        result = TCL_ERROR;
    } else {
        ServerListQueued(dsPtr, poolPtr);
    }
    return result;
}

static int
ServerListAllCmd(Tcl_DString *dsPtr, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,
                 ConnPool *poolPtr, TCL_SIZE_T nargs)
{
    int         result = TCL_OK, checkforproxy = (int)NS_FALSE;
    Ns_ObjvSpec opts[] = {
        {"-checkforproxy", Ns_ObjvBool, &checkforproxy, INT2PTR(NS_TRUE)},
        {NULL, NULL,  NULL, NULL}
    };

    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(objv != NULL);
    NS_NONNULL_ASSERT(poolPtr != NULL);

    if (Ns_ParseObjv(opts, NULL, interp, objc-nargs, objc, objv) != NS_OK) {
        result = TCL_ERROR;
    } else {
        ServerListActive(dsPtr, poolPtr, (bool)checkforproxy, NS_FALSE, NS_FALSE);
        ServerListQueued(dsPtr, poolPtr);
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * NsTclServerObjCmd --
 *
 *      Implements "ns_server". This command provides configuration and status
 *      information about a server.
 *
 * Results:
 *      A standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

int
NsTclServerObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    const NsInterp *itPtr = clientData;
    int             subcmd = 0, effective = 0, result = TCL_OK;
    TCL_SIZE_T      nargs = 0;
    NsServer       *servPtr = NULL;
    ConnPool       *poolPtr;
    char           *pool = NULL;
    Tcl_DString     ds, *dsPtr = &ds;
#ifdef NS_WITH_DEPRECATED
    char           *optArg = NULL;
#endif

    enum {
        SActiveIdx, SAllIdx, SAuthprocsIdx,
        SCharsetIdx, SConnectionRateLimitIdx, SConnectionsIdx,
        SFiltersIdx,
        SHostsIdx,
#ifdef NS_WITH_DEPRECATED
        SKeepaliveIdx,
#endif
        SLogdirIdx,
        SMapIdx, SMappedIdx,
        SMaxthreadsIdx, SMinthreadsIdx,
        SModulesIdx,
        SPagedirIdx, SPoolFullEventIdx, SPoolRateLimitIdx, SPoolsIdx,
        SQueuedIdx,
        SRealmIdx, SRequestprocsIdx,
        SServerdirIdx, SStatsIdx,
        STcllibIdx, SThreadsIdx, STracesIdx,
        SUnmapIdx,
        SUrl2fileIdx, SVhostenabledIdx, SWaitingIdx
    };

    static Ns_ObjvTable subcmds[] = {
        {"active",              (unsigned int)SActiveIdx},
        {"all",                 (unsigned int)SAllIdx},
        {"authprocs",           (unsigned int)SAuthprocsIdx},
        {"charset",             (unsigned int)SCharsetIdx},
        {"connectionratelimit", (unsigned int)SConnectionRateLimitIdx},
        {"connections",         (unsigned int)SConnectionsIdx},
        {"filters",             (unsigned int)SFiltersIdx},
        {"hosts",               (unsigned int)SHostsIdx},
#ifdef NS_WITH_DEPRECATED
        {"keepalive",           (unsigned int)SKeepaliveIdx},
#endif
        {"logdir",              (unsigned int)SLogdirIdx},
        {"map",                 (unsigned int)SMapIdx},
        {"mapped",              (unsigned int)SMappedIdx},
        {"maxthreads",          (unsigned int)SMaxthreadsIdx},
        {"minthreads",          (unsigned int)SMinthreadsIdx},
        {"modules",             (unsigned int)SModulesIdx},
        {"pagedir",             (unsigned int)SPagedirIdx},
        {"poolfullevent",       (unsigned int)SPoolFullEventIdx},
        {"poolratelimit",       (unsigned int)SPoolRateLimitIdx},
        {"pools",               (unsigned int)SPoolsIdx},
        {"queued",              (unsigned int)SQueuedIdx},
        {"realm",               (unsigned int)SRealmIdx},
        {"requestprocs",        (unsigned int)SRequestprocsIdx},
        {"serverdir",           (unsigned int)SServerdirIdx},
        {"stats",               (unsigned int)SStatsIdx},
        {"tcllib",              (unsigned int)STcllibIdx},
        {"threads",             (unsigned int)SThreadsIdx},
        {"traces",              (unsigned int)STracesIdx},
        {"unmap",               (unsigned int)SUnmapIdx},
        {"url2file",            (unsigned int)SUrl2fileIdx},
        {"vhostenabled",        (unsigned int)SVhostenabledIdx},
        {"waiting",             (unsigned int)SWaitingIdx},
        {NULL,                  0u}
    };
    Ns_ObjvSpec opts[] = {
        {"-server", Ns_ObjvServer,  &servPtr, NULL},
        {"-pool",   Ns_ObjvString,  &pool,    NULL},
        {"--",      Ns_ObjvBreak,   NULL,     NULL},
        {NULL, NULL,  NULL, NULL}
    };
    Ns_ObjvSpec serverdirOpts[] = {
        {"-effective", Ns_ObjvBool,   &effective, INT2PTR(NS_TRUE)},
        {NULL, NULL,  NULL, NULL}
    };
    Ns_ObjvSpec args[] = {
        {"subcmd",  Ns_ObjvIndex,  &subcmd,   subcmds},
        {"?arg",    Ns_ObjvArgs,   &nargs,    NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (unlikely(Ns_ParseObjv(opts, args, interp, 1, objc, objv) != NS_OK)) {
        return TCL_ERROR;
    }

    if ((subcmd == SPoolsIdx
         || subcmd == SAuthprocsIdx
         || subcmd == SCharsetIdx
         || subcmd == SFiltersIdx
         || subcmd == SHostsIdx
         || subcmd == SLogdirIdx
         || subcmd == SPagedirIdx
         || subcmd == SRealmIdx
         || subcmd == SRequestprocsIdx
         || subcmd == SUrl2fileIdx
         || subcmd == SVhostenabledIdx
         )
        && pool != NULL) {
            Ns_TclPrintfResult(interp, "option -pool is not allowed for this subcommand");
            return TCL_ERROR;
    }

#ifdef NS_WITH_DEPRECATED
    /*
     * Legacy handling for the following commands:
     *
     *    ns_server active ?pool?
     *    ns_server all ?pool?
     *    ns_server queued ?pool?
     *    ns_server connections ?pool?
     *    ns_server keepalive ?pool?
     *    ns_server pools ?pattern?
     *    ns_server waiting ?pool?
     */

    if (subcmd == SActiveIdx
        || subcmd == SAllIdx
        || subcmd == SQueuedIdx
        || subcmd == SConnectionsIdx
        || subcmd == SKeepaliveIdx
        || subcmd == SPoolsIdx
        || subcmd == SQueuedIdx
        || subcmd == SWaitingIdx
        ) {
        /*
         * Just for backwards compatibility
         */
        if (nargs > 0
            && !(subcmd == SWaitingIdx && Tcl_GetString(objv[objc-nargs])[0] == '-')
            && !(subcmd == SActiveIdx
                 && (STREQ(Tcl_GetString(objv[objc-nargs]), "-checkforproxy")
                     || STREQ(Tcl_GetString(objv[objc-nargs]), "-logidentifier")
                     || STREQ(Tcl_GetString(objv[objc-nargs]), "-timings")))) {
            const char *last = Tcl_GetString(objv[objc-1]);
            bool        validPoolSyntax = (*last != '-');
            bool        legacy = NS_FALSE;

            if (objc >= 1) {
                const char *subCmdName = subcmds[subcmd].key;
                const char *secondLast = Tcl_GetString(objv[objc-2]);

                if (strcmp(subCmdName, secondLast) == 0 && validPoolSyntax) {
                    legacy = NS_TRUE;
                }
            }

            if (legacy) {
                Ns_LogDeprecated(objv, objc, "ns_server ?-pool /value/? ...",
                                 "Passing pool as second argument is deprecated.");
                optArg = Tcl_GetString(objv[objc-1]);
                pool = optArg;

            } else if (validPoolSyntax) {
                /*
                 * trigger usage error
                 */
                if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) != NS_OK) {
                    return TCL_ERROR;
                }
            }
        }
    }
#endif

    if (servPtr == NULL) {
        servPtr = itPtr->servPtr;
    }

    if (pool != NULL) {
        poolPtr = servPtr->pools.firstPtr;
        while (poolPtr != NULL && !STREQ(poolPtr->pool, pool)) {
            poolPtr = poolPtr->nextPtr;
            if (poolPtr != NULL) {
            }
        }
        if (unlikely(poolPtr == NULL)) {
            Ns_TclPrintfResult(interp, "no such pool '%s' for server '%s'", pool, servPtr->server);
            return TCL_ERROR;
        }
    } else {
        poolPtr = servPtr->pools.defaultPtr;
    }

    result = TCL_ERROR;

    switch (subcmd) {
        /*
         * The following subcommands are server specific (do not allow -pool option)
         */
    case SAuthprocsIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Tcl_DStringInit(dsPtr);
            NsGetAuthprocs(dsPtr, servPtr);
            Tcl_DStringResult(interp, dsPtr);
            result = TCL_OK;
        }
        break;

    case SPoolsIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Tcl_Obj *listObj = Tcl_NewListObj(0, NULL);

            for (poolPtr = servPtr->pools.firstPtr; poolPtr != NULL; poolPtr = poolPtr->nextPtr) {
                Tcl_ListObjAppendElement(interp, listObj, Tcl_NewStringObj(poolPtr->pool, TCL_INDEX_NONE));
            }
            Tcl_SetObjResult(interp, listObj);
            result = TCL_OK;
        }
        break;

    case SCharsetIdx: {
        enum {
            CharsetAll = 0u,
            CharsetOutput,
            CharsetUrl,
            CharsetFormFallback
        };
        static Ns_ObjvTable charsetKinds[] = {
            {"output",       CharsetOutput},
            {"url",          CharsetUrl},
            {"formfallback", CharsetFormFallback},
            {NULL,           0u}
        };
        unsigned int kind = CharsetAll;
        Ns_ObjvSpec args[] = {
            {"?kind", Ns_ObjvIndex, &kind, charsetKinds},
            {NULL, NULL, NULL, NULL}
        };
        if (Ns_ParseObjv(NULL, args, interp, objc-nargs, objc, objv) == NS_OK) {
            switch (kind) {
            case 0: {
                Tcl_Obj *resultObj = Tcl_NewDictObj();
                Tcl_DictObjPut(interp, resultObj,
                               NsAtomObj(NS_ATOM_output),
                               Tcl_NewStringObj(servPtr->encoding.outputCharset, TCL_INDEX_NONE));
                Tcl_DictObjPut(interp, resultObj,
                               NsAtomObj(NS_ATOM_url),
                               Tcl_NewStringObj(servPtr->encoding.urlCharset, TCL_INDEX_NONE));
                Tcl_DictObjPut(interp, resultObj,
                               NsAtomObj(NS_ATOM_formfallback),
                               Tcl_NewStringObj(servPtr->encoding.formFallbackCharset, TCL_INDEX_NONE));

                Tcl_SetObjResult(interp, resultObj);
                break;
            }
            case CharsetOutput:
                Tcl_SetObjResult(interp, Tcl_NewStringObj(servPtr->encoding.outputCharset, TCL_INDEX_NONE));
                break;
            case CharsetUrl:
                Tcl_SetObjResult(interp, Tcl_NewStringObj(servPtr->encoding.urlCharset, TCL_INDEX_NONE));
                break;
            case CharsetFormFallback:
                Tcl_SetObjResult(interp, Tcl_NewStringObj(servPtr->encoding.formFallbackCharset, TCL_INDEX_NONE));
                break;
            }
            result = TCL_OK;
        }
        break;
    }

    case SFiltersIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Tcl_DStringInit(dsPtr);
            NsGetFilters(dsPtr, servPtr);
            Tcl_DStringResult(interp, dsPtr);
            result = TCL_OK;
        }
        break;

    case SHostsIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Tcl_HashSearch  search;
            Tcl_HashEntry  *hPtr;
            Tcl_Obj        *listObj = Tcl_NewListObj(0, NULL);

            hPtr = Tcl_FirstHashEntry(&servPtr->hosts, &search);
            while (hPtr != NULL) {
                Tcl_ListObjAppendElement(interp, listObj,
                                         Tcl_NewStringObj(Tcl_GetHashKey(&servPtr->hosts, hPtr), TCL_INDEX_NONE));
                hPtr = Tcl_NextHashEntry(&search);
            }
            Tcl_SetObjResult(interp, listObj);
            result = TCL_OK;
        }
        break;

    case SPagedirIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Tcl_DStringInit(dsPtr);
            NsPageRoot(dsPtr, servPtr, NULL);
            Tcl_DStringResult(interp, dsPtr);
            result = TCL_OK;
        }
        break;

    case SLogdirIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {

            Tcl_DStringInit(dsPtr);
            Ns_LogPath(dsPtr, servPtr->server, "");
            Tcl_DStringResult(interp, dsPtr);
            result = TCL_OK;
        }
        break;

    case SServerdirIdx: {
        if (Ns_ParseObjv(serverdirOpts, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Tcl_DStringInit(dsPtr);
            if (effective) {
                Ns_ServerPath(dsPtr, servPtr->server, NS_SENTINEL);
            } else {
                Tcl_DStringAppend(dsPtr, servPtr->opts.serverdir, TCL_INDEX_NONE);
            }
            Tcl_DStringResult(interp, dsPtr);
            result = TCL_OK;
        }
        break;
    }

    case SRealmIdx: {
        const char *realm = NULL;
        Ns_ObjvSpec realmargs[] = {
            {"?newrealm", Ns_ObjvString, &realm,    NULL},
            {NULL, NULL, NULL, NULL}
        };
        if (Ns_ParseObjv(NULL, realmargs, interp, objc-nargs, objc, objv) == NS_OK) {
            Tcl_DStringInit(dsPtr);
            if (realm == NULL) {
                Ns_RWLockRdLock(&servPtr->opts.rwlock);
                Tcl_DStringAppend(dsPtr, servPtr->opts.realm, TCL_INDEX_NONE);
            } else {
                Ns_RWLockWrLock(&servPtr->opts.rwlock);
                Tcl_DStringAppend(dsPtr, servPtr->opts.realm, TCL_INDEX_NONE);
                if (servPtr->opts.realm != NULL) {
                    ns_free_const(servPtr->opts.realm);
                    servPtr->opts.realm = ns_strdup(realm);
                }
            }
            Ns_RWLockUnlock(&servPtr->opts.rwlock);
            Tcl_DStringResult(interp, dsPtr);
            result = TCL_OK;
        }
        break;
    }

    case SRequestprocsIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Tcl_DStringInit(dsPtr);
            NsGetRequestProcs(dsPtr, servPtr->server);
            Tcl_DStringResult(interp, dsPtr);
            result = TCL_OK;
        }
        break;

    case STracesIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Tcl_DStringInit(dsPtr);
            NsGetTraces(dsPtr, servPtr);
            Tcl_DStringResult(interp, dsPtr);
            result = TCL_OK;
        }
        break;

    case STcllibIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Tcl_SetObjResult(interp, Tcl_NewStringObj(servPtr->tcl.library, TCL_INDEX_NONE));
            result = TCL_OK;
        }
        break;

    case SUrl2fileIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Tcl_DStringInit(dsPtr);
            NsGetUrl2FileProcs(dsPtr, servPtr->server);
            Tcl_DStringResult(interp, dsPtr);
            result = TCL_OK;
        }
        break;

    case SVhostenabledIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Tcl_SetObjResult(interp, Tcl_NewBooleanObj(servPtr->vhost.enabled));
            result = TCL_OK;
        }
        break;

        /*
         * The following subcommands are pool-specific (allow -pool option)
         */

    case SWaitingIdx: {
        bool resetPeak = NS_FALSE;
        Ns_ObjvSpec waitingOpts[] = {
            {"-resetpeak", Ns_ObjvBool, &resetPeak, INT2PTR(NS_TRUE)},
            {NULL, NULL, NULL, NULL}
        };

        if (Ns_ParseObjv(waitingOpts, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            uint32_t waiting;

            if (resetPeak) {
                Ns_MutexLock(&poolPtr->wqueue.lock);
                waiting = poolPtr->wqueue.wait.peak;
                poolPtr->wqueue.wait.peak = Ns_AtomicUint32LoadRelaxed(&poolPtr->wqueue.wait.num);
                Ns_MutexUnlock(&poolPtr->wqueue.lock);
            } else {
                waiting = Ns_AtomicUint32LoadRelaxed(&poolPtr->wqueue.wait.num);
            }
            Tcl_SetObjResult(interp, Tcl_NewIntObj((int)waiting));
            result = TCL_OK;
        }
        break;
    }

#ifdef NS_WITH_DEPRECATED
    case SKeepaliveIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Ns_LogDeprecated(objv, objc, "ns_conn keepalive", NULL);
            Tcl_SetObjResult(interp, Tcl_NewIntObj(0));
            result = TCL_OK;
        }
        break;
#endif

    case SMapIdx:
        result = ServerMapObjCmd(clientData, interp, objc, objv, servPtr, poolPtr, (TCL_SIZE_T)nargs);
        break;

    case SMappedIdx:
        result = ServerMappedObjCmd(clientData, interp, objc, objv, servPtr, (TCL_SIZE_T)nargs);
        break;

    case SModulesIdx:
        result = ServerModulesObjCmd(clientData, interp, objc, objv, servPtr, (TCL_SIZE_T)nargs);
        break;

    case SUnmapIdx:
        result = ServerUnmapObjCmd(clientData, interp, objc, objv, servPtr, (TCL_SIZE_T)nargs);
        break;

    case SMaxthreadsIdx:
        result = ServerMaxThreadsObjCmd(clientData, interp, objc, objv, poolPtr, (TCL_SIZE_T)nargs);
        break;

    case SPoolRateLimitIdx:
        result = ServerPoolRateLimitObjCmd(clientData, interp, objc, objv, poolPtr, (TCL_SIZE_T)nargs);
        break;

    case SConnectionRateLimitIdx:
        result = ServerConnectionRateLimitObjCmd(clientData, interp, objc, objv, poolPtr, (TCL_SIZE_T)nargs);
        break;

    case SMinthreadsIdx:
        result = ServerMinThreadsObjCmd(clientData, interp, objc, objv, poolPtr, (TCL_SIZE_T)nargs);
        break;

    case SConnectionsIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            unsigned long processed;

            Ns_MutexLock(&poolPtr->threads.lock);
            processed = poolPtr->stats.processed;
            Ns_MutexUnlock(&poolPtr->threads.lock);
            Tcl_SetObjResult(interp, Tcl_NewLongObj((long)processed));
            result = TCL_OK;
        }
        break;

    case SStatsIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            unsigned long processed;

            Ns_MutexLock(&poolPtr->threads.lock);
            processed = poolPtr->stats.processed;
            Ns_MutexUnlock(&poolPtr->threads.lock);
            Tcl_DStringInit(dsPtr);

            Ns_DStringPrintf(dsPtr, "requests %lu ", processed);
            Ns_DStringPrintf(dsPtr, "spools %lu ", poolPtr->stats.spool);
            Ns_DStringPrintf(dsPtr, "queued %lu ", poolPtr->stats.queued);
            Ns_DStringPrintf(dsPtr, "dropped %lu ", poolPtr->stats.dropped);
            Ns_DStringPrintf(dsPtr, "sent %" PRIu64 " ",
                             Ns_AtomicUint64LoadRelaxed(&poolPtr->rate.bytesSent));
            Ns_DStringPrintf(dsPtr, "connthreads %lu", poolPtr->stats.connthreads);

            Tcl_DStringAppend(dsPtr, " accepttime ", 12);
            Ns_DStringAppendTime(dsPtr, &poolPtr->stats.acceptTime);

            Tcl_DStringAppend(dsPtr, " queuetime ", 11);
            Ns_DStringAppendTime(dsPtr, &poolPtr->stats.queueTime);

            Tcl_DStringAppend(dsPtr, " filtertime ", 12);
            Ns_DStringAppendTime(dsPtr, &poolPtr->stats.filterTime);

            Tcl_DStringAppend(dsPtr, " runtime ", 9);
            Ns_DStringAppendTime(dsPtr, &poolPtr->stats.runTime);

            Tcl_DStringAppend(dsPtr, " tracetime ", 11);
            Ns_DStringAppendTime(dsPtr, &poolPtr->stats.traceTime);

            Tcl_DStringResult(interp, dsPtr);
            result = TCL_OK;
        }
        break;

    case SThreadsIdx:
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Ns_MutexLock(&poolPtr->threads.lock);
            Ns_TclPrintfResult(interp,
                               "min %d max %d current %d idle %d stopping 0",
                               poolPtr->threads.min, poolPtr->threads.max,
                               poolPtr->threads.current, poolPtr->threads.idle);
            Ns_MutexUnlock(&poolPtr->threads.lock);
            result = TCL_OK;
        }
        break;

    case SPoolFullEventIdx:
        /* A trusted Tcl consumer enables and drains one slot per pool. */
        if (Ns_ParseObjv(NULL, NULL, interp, objc-nargs, objc, objv) == NS_OK) {
            Ns_Time  at;
            int      waiting, maxconns;
            bool     rejectoverrun;
            uint64_t suppressed, skipped;

            Ns_MutexLock(&poolPtr->wqueue.lock);
            poolPtr->wqueue.fullCaptureEnabled = NS_TRUE;
            at = poolPtr->wqueue.fullCaptureTime;
            poolPtr->wqueue.fullCaptureTime.sec = 0;
            waiting = poolPtr->wqueue.fullCaptureWaiting;
            maxconns = poolPtr->wqueue.maxconns;
            rejectoverrun = poolPtr->wqueue.rejectoverrun;
            suppressed = poolPtr->wqueue.fullCaptureSuppressed;
            skipped = poolPtr->wqueue.fullCaptureSkipped;
            poolPtr->wqueue.fullCaptureSkipped = 0u;
            Ns_MutexUnlock(&poolPtr->wqueue.lock);
            result = TCL_OK;
            if (at.sec != 0) {
                Tcl_Obj *items[] = {
                    NsAtomObj(NS_ATOM_at), Ns_TclNewTimeObj(&at),
                    NsAtomObj(NS_ATOM_waiting), Tcl_NewIntObj(waiting),
                    NsAtomObj(NS_ATOM_maxConnections), Tcl_NewIntObj(maxconns),
                    NsAtomObj(NS_ATOM_rejectOverrun), Tcl_NewBooleanObj(rejectoverrun),
                    NsAtomObj(NS_ATOM_suppressed), Tcl_NewWideIntObj((Tcl_WideInt)suppressed),
                    NsAtomObj(NS_ATOM_skipped), Tcl_NewWideIntObj((Tcl_WideInt)skipped)
                };
                Tcl_SetObjResult(interp, Tcl_NewListObj((TCL_SIZE_T)(sizeof(items) / sizeof(items[0])), items));
            }
        } else {
            result = TCL_ERROR;
        }
        break;

    case SActiveIdx:
        Tcl_DStringInit(dsPtr);
        result = ServerListActiveCmd(dsPtr, interp, objc, objv, poolPtr, (TCL_SIZE_T)nargs);
        if (likely(result == TCL_OK)) {
            Tcl_DStringResult(interp, dsPtr);
        } else {
            Tcl_DStringFree(dsPtr);
        }
        break;

    case SQueuedIdx:
        Tcl_DStringInit(dsPtr);
        result = ServerListQueuedCmd(dsPtr, interp, objc, objv, poolPtr, (TCL_SIZE_T)nargs);
        if (likely(result == TCL_OK)) {
            Tcl_DStringResult(interp, dsPtr);
        } else {
            Tcl_DStringFree(dsPtr);
        }
        break;

    case SAllIdx:
        Tcl_DStringInit(dsPtr);
        result = ServerListAllCmd(dsPtr, interp, objc, objv, poolPtr, (TCL_SIZE_T)nargs);
        if (likely(result == TCL_OK)) {
            Tcl_DStringResult(interp, dsPtr);
        } else {
            Tcl_DStringFree(dsPtr);
        }
        break;

    default:
        /* should never happen */
        assert(subcmd && 0);
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * NsStartServer --
 *
 *      Start the core connection thread interface.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Minimum connection threads may be created.
 *
 *----------------------------------------------------------------------
 */

void
NsStartServer(const NsServer *servPtr)
{
    ConnPool *poolPtr;
    int       n;

    NS_NONNULL_ASSERT(servPtr != NULL);

    poolPtr = servPtr->pools.firstPtr;
    while (poolPtr != NULL) {
        poolPtr->threads.idle = 0;
        poolPtr->threads.current = poolPtr->threads.min;
        poolPtr->threads.creating = poolPtr->threads.min;
        for (n = 0; n < poolPtr->threads.min; ++n) {
            CreateConnThread(poolPtr, NULL);
        }
        poolPtr = poolPtr->nextPtr;
    }
    NsAsyncWriterQueueEnable();
}


/*
 *----------------------------------------------------------------------
 *
 * WakeupConnThreads --
 *
 *      Wake up every idle connection thread of the specified pool.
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
WakeupConnThreads(ConnPool *poolPtr) {
    int i;

    NS_NONNULL_ASSERT(poolPtr != NULL);

    /*
     * Synchronize with the idle transition in NsConnThread. Either the
     * worker published its idle state before this lock was acquired, or
     * it will see shutdown before waiting. Drop the lock before signaling.
     */
    Ns_MutexLock(&poolPtr->tqueue.lock);
    Ns_MutexUnlock(&poolPtr->tqueue.lock);

    /*
     * Thread slots live for the lifetime of the pool. Inspect their atomic
     * state without tqueue.lock: an idle trace can hold argPtr->lock while
     * calling diagnostics which acquire tqueue.lock. Holding tqueue.lock
     * while waiting for that worker would deadlock shutdown.
     *
     * A slot changing state before we signal needs at most a harmless
     * spurious wakeup; no queue links or connection fields are accessed.
     */
    /* Reducing maxthreads does not move or retire existing slots. */
    for (i = 0; i < poolPtr->wqueue.maxconns; i++) {
        ConnThreadArg *argPtr = &poolPtr->tqueue.args[i];

        if (Ns_AtomicUint32LoadAcquire(&argPtr->state) == connThread_idle) {
            Ns_MutexLock(&argPtr->lock);
            Ns_CondSignal(&argPtr->cond);
            Ns_MutexUnlock(&argPtr->lock);
        }
    }
}


/*
 *----------------------------------------------------------------------
 *
 * NsStopServer --
 *
 *      Signal and wait for connection threads to exit.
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
NsStopServer(NsServer *servPtr)
{
    ConnPool *poolPtr;

    NS_NONNULL_ASSERT(servPtr != NULL);

    Ns_Log(Notice, "server [%s]: stopping", servPtr->server);
    Ns_AtomicUint32StoreRelease(&servPtr->pools.shutdown, 1u);
    poolPtr = servPtr->pools.firstPtr;
    while (poolPtr != NULL) {
        WakeupConnThreads(poolPtr);
        poolPtr = poolPtr->nextPtr;
    }
}

void
NsWaitServer(NsServer *servPtr, const Ns_Time *toPtr)
{
    ConnPool     *poolPtr;
    Ns_Thread     joinThread;
    Ns_ReturnCode status;

    NS_NONNULL_ASSERT(servPtr != NULL);
    NS_NONNULL_ASSERT(toPtr != NULL);

    status = NS_OK;
    poolPtr = servPtr->pools.firstPtr;
    Ns_MutexLock(&servPtr->pools.lock);
    while (poolPtr != NULL && status == NS_OK) {
        while (status == NS_OK) {
            bool running;

            Ns_MutexLock(&poolPtr->threads.lock);
            /*
             * Keep the worker count and queue check together. A dispatcher
             * can reserve a replacement during shutdown to drain admitted
             * work. Do not let it start and dequeue between these reads.
             */
            running = (poolPtr->threads.current > 0
                       || Ns_AtomicUint32LoadRelaxed(&poolPtr->wqueue.wait.num) != 0u);
            Ns_MutexUnlock(&poolPtr->threads.lock);
            if (!running) {
                break;
            }
            status = Ns_CondTimedWait(&poolPtr->wqueue.cond,
                                      &servPtr->pools.lock, toPtr);
        }
        poolPtr = poolPtr->nextPtr;
    }
    joinThread = servPtr->pools.joinThread;
    servPtr->pools.joinThread = NULL;
    Ns_MutexUnlock(&servPtr->pools.lock);
    if (status != NS_OK) {
      Ns_Log(Warning, "server [%s]: timeout waiting for connection thread exit", servPtr->server);
    } else {
        if (joinThread != NULL) {
            Ns_ThreadJoin(&joinThread, NULL);
        }
        Ns_Log(Notice, "server [%s]: connection threads stopped", servPtr->server);
    }
}


/*
 *----------------------------------------------------------------------
 *
 * NsConnArgProc --
 *
 *      Ns_GetProcInfo callback for a running conn thread.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      See AppendConn.
 *
 *----------------------------------------------------------------------
 */
void
NsConnArgProc(Tcl_DString *dsPtr, const void *arg)
{
    const ConnThreadArg *argPtr = arg;

    NS_NONNULL_ASSERT(dsPtr != NULL);

    if (arg != NULL) {
        ConnPool *poolPtr = argPtr->poolPtr;

        Ns_MutexLock(&poolPtr->tqueue.lock);
        {
            Conn *connPtr = argPtr->connPtr;

            if (argPtr->connPtr != NULL) {
                uint32_t stateValue = Ns_AtomicUint32LoadAcquire(&connPtr->state);

                AppendConn(dsPtr, connPtr, (NsConnState)stateValue, NS_FALSE, NS_FALSE, NS_FALSE);
            } else {
                Tcl_DStringAppendElement(dsPtr, NS_EMPTY_STRING);
            }
        }
        Ns_MutexUnlock(&poolPtr->tqueue.lock);
    } else {
        Tcl_DStringAppendElement(dsPtr, NS_EMPTY_STRING);
    }
}


/*
 *----------------------------------------------------------------------
 *
 * ConnThreadSetName --
 *
 *      Set the conn thread name based on server name, pool name, threadID and
 *      connID. The pool name is always non-null, but might have an empty
 *      string as "name".
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Update thread name (internally just a printf operation)
 *
 *----------------------------------------------------------------------
 */
#define CONN_LOG_IDENTIFIER_FORMAT "-conn:%s:%s:%" PRIuPTR ":%" PRIuPTR "-"

static void
ConnThreadSetName(const char *server, const char *pool, uintptr_t threadId, uintptr_t connId)
{
    NS_NONNULL_ASSERT(server != NULL);
    NS_NONNULL_ASSERT(pool != NULL);

    Ns_ThreadSetName(CONN_LOG_IDENTIFIER_FORMAT,
                     server, NsPoolName(pool), threadId, connId);
}


/*
 *----------------------------------------------------------------------
 *
 * NsConnThread --
 *
 *      Main connection service thread.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Connections are removed from the waiting queue and serviced.
 *
 *----------------------------------------------------------------------
 */

void
NsConnThread(void *arg)
{
    ConnThreadArg *argPtr;
    ConnPool      *poolPtr;
    NsServer      *servPtr;
    Conn          *connPtr = NULL;
    Driver        *lastDrvPtr = NULL;
    Ns_Time        wait, *timePtr = &wait;
    uintptr_t      threadId;
    bool           duringShutdown, fromQueue, retiring = NS_FALSE, wakeup;
    int            cpt, ncons;
    Ns_ReturnCode  status = NS_OK;
    Ns_Time        timeout;
    const char    *exitMsg;
    Ns_Thread      joinThread;
    Ns_Mutex      *threadsLockPtr, *tqueueLockPtr, *wqueueLockPtr;

    NS_NONNULL_ASSERT(arg != NULL);

    /*
     * Set the ConnThreadArg into thread local storage and get the id
     * of the thread.
     */
    argPtr = arg;
    poolPtr = argPtr->poolPtr;
    assert(poolPtr != NULL);

    tqueueLockPtr  = &poolPtr->tqueue.lock;
    Ns_TlsSet(&argtls, argPtr);

    Ns_AtomicUint32StoreRelease(&argPtr->state, (uint32_t)connThread_warmup);

    threadsLockPtr = &poolPtr->threads.lock;

    Ns_MutexLock(threadsLockPtr);
    threadId = poolPtr->threads.nextid++;
    if (poolPtr->threads.creating > 0) {
        poolPtr->threads.creating--;
    }
    Ns_MutexUnlock(threadsLockPtr);

    servPtr = poolPtr->servPtr;
    ConnThreadSetName(servPtr->server, poolPtr->pool, threadId, 0);

    Ns_ThreadSelf(&joinThread);
    cpt     = poolPtr->threads.connsperthread;
    ncons   = cpt;
    timeout = poolPtr->threads.timeout;

    assert(cpt >= 0);

    NsLogMemoryStats("connthread start", poolPtr, threadId, NULL);

    /*
     * Initialize the connection thread with the blueprint to avoid
     * the initialization delay when the first connection comes in.
     */
    {
        Tcl_Interp *interp;
        Ns_Time     start, end, diff;

        Ns_GetTime(&start);
        interp = NsTclAllocateInterp(servPtr);
        Ns_GetTime(&end);
        Ns_DiffTime(&end, &start, &diff);
        Ns_Log(Notice, "thread initialized (" NS_TIME_FMT " secs)",
               (int64_t)diff.sec, diff.usec);
        Ns_TclDeAllocateInterp(interp);
        Ns_AtomicUint32StoreRelaxed(&argPtr->state, connThread_ready);
        NsLogMemoryStats("connthread after warmup", poolPtr, threadId, NULL);
    }

    wqueueLockPtr  = &poolPtr->wqueue.lock;

    /*
     * Start handling connections.
     */

retry:
    for (;;) {
        bool     debug;
        Ns_Time  acceptTimestamp, queueTimestamp, dequeueTimestamp, filterDoneTimestamp;
        int      waiting = 0, idle = 0, current = 0, lowwater = 0;

        /*
         * We are ready to process requests. Pick it either a request
         * from the waiting queue, or go to a waiting state and add
         * yourself to the conn thread queue.
         */
        assert(argPtr->connPtr == NULL);
        assert(Ns_AtomicUint32LoadRelaxed(&argPtr->state) == (uint32_t)connThread_ready);

        /*
         * Serialize the entire queued-work/idle transition with dispatchers.
         * Otherwise a dispatcher can see no idle thread, then enqueue work
         * after this worker saw an empty queue but before it becomes idle.
         */
        Ns_MutexLock(tqueueLockPtr);
        connPtr = NULL;
        Ns_MutexLock(wqueueLockPtr);
        if (poolPtr->wqueue.wait.firstPtr != NULL) {
            /*
             * There are waiting requests.  Pull the first connection of
             * the waiting list and assign it to the ConnThreadArg.
             */
            connPtr = poolPtr->wqueue.wait.firstPtr;
            poolPtr->wqueue.wait.firstPtr = connPtr->nextPtr;
            if (poolPtr->wqueue.wait.lastPtr == connPtr) {
                poolPtr->wqueue.wait.lastPtr = NULL;
            }
            connPtr->nextPtr = NULL;
            (void)Ns_AtomicUint32FetchSubAcqRel(&poolPtr->wqueue.wait.num, 1u);

            Ns_AtomicUint32StoreRelaxed(&connPtr->state,
                                        (uint32_t)NS_CONN_STATE_PREPARING);
        }
        Ns_MutexUnlock(wqueueLockPtr);

        fromQueue = (connPtr != NULL);
        if (fromQueue) {
            argPtr->connPtr = connPtr;
            Ns_DListAppend(&connPtr->poolPtr->inuse, connPtr);
            Ns_AtomicUint32StoreRelease(&argPtr->state,
                                        (uint32_t)connThread_busy);
            Ns_MutexUnlock(tqueueLockPtr);
        }

        if (argPtr->connPtr == NULL) {
            /*
             * There is nothing urgent to do. We can add ourself to the
             * conn thread queue.
             */
            Ns_MutexLock(threadsLockPtr);
            poolPtr->threads.idle++;
            Ns_MutexUnlock(threadsLockPtr);

            /*
             * tqueueLockPtr is still held from the queued-work check.
             */

            /*
             * Obtain the condition-variable mutex before making this thread
             * available to dispatchers. A dispatcher that selects this thread
             * will block on argPtr->lock until the worker enters the condition
             * wait, preventing a lost wakeup.
             */
            Ns_MutexLock(&argPtr->lock);
            argPtr->nextPtr = poolPtr->tqueue.nextPtr;
            poolPtr->tqueue.nextPtr = argPtr;

            /*
             * Publish the completed transition to the idle state. In particular,
             * connPtr has already been cleared before this point.
             */
            Ns_AtomicUint32StoreRelease(&argPtr->state,
                                        (uint32_t)connThread_idle);
            Ns_MutexUnlock(tqueueLockPtr);

            while (Ns_AtomicUint32LoadAcquire(&servPtr->pools.shutdown) == 0u) {

                Ns_GetTime(timePtr);
                Ns_IncrTime(timePtr, timeout.sec, timeout.usec);

                /*
                 * Wait until someone wakes us up, or a timeout happens.
                 */
                status = Ns_CondTimedWait(&argPtr->cond, &argPtr->lock, timePtr);

                /*
                 * Dispatch publishes the assignment under tqueue.lock.
                 * Check its atomic state even on a timeout.
                 */
                if (Ns_AtomicUint32LoadAcquire(&argPtr->state) == connThread_assigned) {
                    break;
                }
                if (unlikely(status == NS_TIMEOUT)) {
                    /*
                     * Count each idle departure once. A starting thread
                     * may still fail to obtain a slot. Keep retiring workers
                     * in current until the normal exit and join protocol.
                     */
                    Ns_MutexLock(threadsLockPtr);
                    if (poolPtr->threads.current - poolPtr->threads.creating
                        - poolPtr->threads.retiring > poolPtr->threads.min) {
                        poolPtr->threads.retiring++;
                        retiring = NS_TRUE;
                    }
                    Ns_MutexUnlock(threadsLockPtr);
                    if (!retiring) {
                        NsIdleCallback(servPtr);
                        continue;
                    }
                    break;
                }

                Ns_Log(Debug, "Unexpected condition after CondTimedWait; maybe shutdown?");
            }

            Ns_MutexUnlock(&argPtr->lock);

            {
                uint32_t state;

                state = Ns_AtomicUint32LoadAcquire(&argPtr->state);

                if (state == (uint32_t)connThread_assigned) {
                    /*
                     * The acquire load makes the dispatcher's connPtr assignment
                     * visible. The dispatcher has already removed us from tqueue.
                     */
                    connPtr = argPtr->connPtr;

                    Ns_AtomicUint32StoreRelease(&argPtr->state,
                                                (uint32_t)connThread_busy);

                } else {
                    /*
                     * Possible timeout or spurious wakeup. Serialize with a concurrent
                     * dispatcher and recheck the state.
                     */
                    Ns_MutexLock(tqueueLockPtr);

                    state = Ns_AtomicUint32LoadAcquire(&argPtr->state);

                    if (state == (uint32_t)connThread_idle) {
                        /*
                         * Still idle and still linked: remove this thread from tqueue.
                         */
                        /*
                         * We were not signaled on purpose, so we have to dequeue
                         * the current thread.
                         */
                        ConnThreadArg *aPtr, **prevPtr;

                        for (aPtr = poolPtr->tqueue.nextPtr, prevPtr = &poolPtr->tqueue.nextPtr;
                             aPtr != NULL;
                             prevPtr = &aPtr->nextPtr, aPtr = aPtr->nextPtr) {
                            if (aPtr == argPtr) {
                                /*
                                 * This request is for us.
                                 */
                                *prevPtr = aPtr->nextPtr;
                                argPtr->nextPtr = NULL;
                                break;
                            }
                        }
                        connPtr = NULL;
                    } else {
                        assert(state == (uint32_t)connThread_assigned);
                        connPtr = argPtr->connPtr;
                    }

                    Ns_AtomicUint32StoreRelease(&argPtr->state,
                                                (uint32_t)connThread_busy);

                    Ns_MutexUnlock(tqueueLockPtr);
                }
            }

            Ns_MutexLock(threadsLockPtr);
            poolPtr->threads.idle--;
            if (retiring && connPtr != NULL) {
                /* A late assignment cancels the idle departure. */
                poolPtr->threads.retiring--;
                retiring = NS_FALSE;
            }
            Ns_MutexUnlock(threadsLockPtr);

            /*
             * The dispatcher may have assigned a connection before we
             * unlinked ourselves. Finish that handoff even on shutdown.
             */
            if (connPtr == NULL) {
                exitMsg = Ns_AtomicUint32LoadAcquire(&servPtr->pools.shutdown) != 0u
                    ? "shutdown pending" : "idle thread terminates";
                break;
            }
        }

        connPtr = argPtr->connPtr;
        assert(connPtr != NULL);

        Ns_GetTime(&connPtr->requestDequeueTime);

        /*
         * Run the connection if possible (requires a valid sockPtr and a
         * successful NsGetRequest() operation).
         */
        if (likely(connPtr->sockPtr != NULL)) {
            /*
             * Get the request from the sockPtr (either from read-ahead or via
             * parsing).
             */
            connPtr->reqPtr = NsGetRequest(connPtr->sockPtr, &connPtr->requestDequeueTime);

            /*
             * If there is no request, produce a warning and close the
             * connection.
             */
            if (connPtr->reqPtr == NULL) {
                Ns_Log(Warning, "connPtr %p has no reqPtr, close this connection", (void *)connPtr);
                (void) Ns_ConnClose((Ns_Conn *)connPtr);
            } else {
                /*
                 * Everything is supplied, run the request. ConnRun()
                 * closes finally the connection.
                 */
                connPtr->logThreadId = threadId;
                ConnThreadSetName(servPtr->server, poolPtr->pool, threadId, connPtr->id);

                if (Ns_LogSeverityEnabled(Ns_LogMemoryDebug)) {
                    Tcl_DString ds;
                    size_t      memBefore = 0u;
                    const char *requestLine = "no request line available";

                    /* CHECK isn't connPtr->reqPtr != NULL here always != NULL ??? */

                    if (connPtr->reqPtr != NULL && connPtr->reqPtr->request.line != NULL) {
                        requestLine = connPtr->reqPtr->request.line;
                    }

                    Tcl_DStringInit(&ds);
                    Tcl_DStringAppend(&ds, requestLine, TCL_INDEX_NONE);
                    (void) NsTcmallocGetNumericProperty("generic.current_allocated_bytes",
                                                        &memBefore);
                    ConnRun(connPtr);
                    NsLogMemoryStatsDelta("after request", poolPtr, threadId, ds.string,
                                          memBefore, 8u * 1024u * 1024u);
                    Tcl_DStringFree(&ds);
                } else {
                    ConnRun(connPtr);
                }
            }
        } else {
            /*
             * If we have no sockPtr, we can't do much here.
             */
            Ns_Log(Warning, "connPtr %p has no socket, close this connection", (void *)connPtr);
            (void) Ns_ConnClose((Ns_Conn *)connPtr);
        }

        /*
         * Protect connPtr->headers (and other members) against other threads,
         * since we are deallocating its content. This is especially important
         * for e.g. "ns_server active" since it accesses the header fields.
         */
        connPtr->flags &= ~NS_CONN_CONFIGURED;
        Ns_SetTrunc(connPtr->headers, 0);

        Ns_MutexLock(tqueueLockPtr);
        argPtr->connPtr = NULL;
        Ns_AtomicUint32StoreRelease(&argPtr->state, connThread_ready);
        Ns_MutexUnlock(tqueueLockPtr);

        debug = (cpt > 0) && Ns_LogSeverityEnabled(Debug);

        if (debug) {
            acceptTimestamp     = connPtr->acceptTime;
            queueTimestamp      = connPtr->requestQueueTime;
            dequeueTimestamp    = connPtr->requestDequeueTime;
            filterDoneTimestamp = connPtr->filterDoneTime;
        }
        lastDrvPtr = connPtr->drvPtr;

        /*
         * Push connection to the free list.
         */
        if (connPtr->prevPtr != NULL) {
            connPtr->prevPtr->nextPtr = connPtr->nextPtr;
        }
        if (connPtr->nextPtr != NULL) {
            connPtr->nextPtr->prevPtr = connPtr->prevPtr;
        }
        connPtr->prevPtr = NULL;

        if (cpt > 0) {
            --ncons;
        }

        Ns_MutexLock(wqueueLockPtr);
        connPtr->nextPtr = poolPtr->wqueue.freePtr;
        poolPtr->wqueue.freePtr = connPtr;

        /*
         * Get a consistent snapshot of the controlling variables.
         */
        if (cpt > 0) {
            waiting  = (int)Ns_AtomicUint32LoadRelaxed(&poolPtr->wqueue.wait.num);
            lowwater = poolPtr->wqueue.lowwatermark;

            Ns_MutexLock(threadsLockPtr);
            idle    = poolPtr->threads.idle;
            current = poolPtr->threads.current;
            Ns_MutexUnlock(threadsLockPtr);
        }

        Ns_MutexUnlock(wqueueLockPtr);

        if (cpt > 0) {
            if (debug) {
                Ns_Time now, acceptTime, queueTime;
                Ns_Time filterTime, netRunTime, runTime, fullTime;

                Ns_DiffTime(&queueTimestamp, &acceptTimestamp, &acceptTime);
                Ns_DiffTime(&dequeueTimestamp, &queueTimestamp, &queueTime);
                Ns_DiffTime(&filterDoneTimestamp, &dequeueTimestamp, &filterTime);

                Ns_GetTime(&now);
                Ns_DiffTime(&now, &dequeueTimestamp, &runTime);
                Ns_DiffTime(&now, &filterDoneTimestamp, &netRunTime);
                Ns_DiffTime(&now, &queueTimestamp, &fullTime);

                Ns_Log(Debug,
                       "[%d] end of job, waiting %d current %d idle %d ncons %d fromQueue %d"
                       " start " NS_TIME_FMT
                       " " NS_TIME_FMT
                       " accept " NS_TIME_FMT
                       " queue " NS_TIME_FMT
                       " filter " NS_TIME_FMT
                       " run " NS_TIME_FMT
                       " netrun " NS_TIME_FMT
                       " total " NS_TIME_FMT,
                       ThreadNr(poolPtr, argPtr),
                       waiting, current, idle, ncons, fromQueue ? 1 : 0,
                       (int64_t)acceptTimestamp.sec, acceptTimestamp.usec,
                       (int64_t)queueTimestamp.sec, queueTimestamp.usec,
                       (int64_t)acceptTime.sec, acceptTime.usec,
                       (int64_t)queueTime.sec, queueTime.usec,
                       (int64_t)filterTime.sec, filterTime.usec,
                       (int64_t)runTime.sec, runTime.usec,
                       (int64_t)netRunTime.sec, netRunTime.usec,
                       (int64_t)fullTime.sec, fullTime.usec);
            }

            if (waiting > 0) {
                /*
                 * There are waiting requests. Work on those unless we
                 * are expiring or we are already under the lowwater
                 * mark of connection threads, or we are the last man
                 * standing.
                 */
                if (ncons > 0 || waiting > lowwater || current <= 1) {
                    continue;
                }
            }

            if (ncons <= 0) {
                exitMsg = "exceeded max connections per thread";
                break;
            }
        }
    }

    {
        int available;

        /*
         * The queue and the minimum can change after the decision to exit.
         * Serialize the final check and count change with both dispatch
         * (tqueue.lock) and NsWaitServer (pools.lock). No worker lock is
         * held here, and all queue publications take tqueue.lock.
         */
        Ns_MutexLock(tqueueLockPtr);
        Ns_MutexLock(&servPtr->pools.lock);
        duringShutdown = (Ns_AtomicUint32LoadAcquire(&servPtr->pools.shutdown) != 0u);
        Ns_MutexLock(threadsLockPtr);
        if (retiring) {
            poolPtr->threads.retiring--;
        }

        /*
         * A starting thread may still fail to get a slot. Other departing
         * workers must pass this same check before they can leave.
         */
        available = poolPtr->threads.current - poolPtr->threads.creating;
        if ((retiring && !duringShutdown && available <= poolPtr->threads.min)
            || (available <= 1 && Ns_AtomicUint32LoadRelaxed(&poolPtr->wqueue.wait.num) != 0u)) {
            retiring = NS_FALSE;
            Ns_AtomicUint32StoreRelease(&argPtr->state, (uint32_t)connThread_ready);
            Ns_MutexUnlock(threadsLockPtr);
            Ns_MutexUnlock(&servPtr->pools.lock);
            Ns_MutexUnlock(tqueueLockPtr);
            goto retry;
        }
        Ns_AtomicUint32StoreRelaxed(&argPtr->state, connThread_dead);
        poolPtr->threads.current--;
        wakeup = (poolPtr->threads.current < poolPtr->threads.min);
        Ns_MutexUnlock(threadsLockPtr);
        Ns_MutexUnlock(tqueueLockPtr);

        joinThread = servPtr->pools.joinThread;
        Ns_ThreadSelf(&servPtr->pools.joinThread);
        if (duringShutdown) {
            Ns_CondSignal(&poolPtr->wqueue.cond);
        }
        Ns_MutexUnlock(&servPtr->pools.lock);
    }

    if (joinThread != NULL) {
        Ns_ThreadJoin(&joinThread, NULL);
        NsLogMemoryStats("connthread after join previous",
                       poolPtr, threadId, NULL);
    }

    Ns_Log(Notice, "exiting: %s", exitMsg);

    Ns_AtomicUint32StoreRelease(&argPtr->state, connThread_free);

    /*
     * A retry needs a reusable slot. Shutdown may have started while
     * joining the previous worker, so recheck before waking the driver.
     */
    if (wakeup && lastDrvPtr != NULL
        && Ns_AtomicUint32LoadAcquire(&servPtr->pools.shutdown) == 0u) {
        NsWakeupDriver(lastDrvPtr);
    }

    NsLogMemoryStats("connthread before exit",
                      poolPtr, threadId, exitMsg);
    Ns_ThreadExit(argPtr);
}

/*
 *----------------------------------------------------------------------
 *
 * NsHeaderSetGet --
 *
 *      Return an Ns_Set for request headers with some defaults.
 *
 * Results:
 *      Ns_Set *
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
Ns_Set *NsHeaderSetGet(size_t size)
{
    Ns_Set *result;

    result = Ns_SetCreateSz(NS_SET_NAME_REQUEST, MAX(10, size));
    result->flags |= NS_SET_OPTION_NOCASE;
#ifdef NS_SET_DSTRING
    NsSetDataPrealloc(result, 4095);
#endif

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * ConnRun --
 *
 *      Run the actual non-null request and close it finally the connection.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Potential side-effects caused by the callbacks.
 *
 *----------------------------------------------------------------------
 */
static void
ConnRun(Conn *connPtr)
{
    Sock           *sockPtr;
    Ns_Conn        *conn;
    NsServer       *servPtr;
    Ns_ReturnCode   status;
    const char     *auth, *processingStage;
    PoolFullTiming  timing = {0};
    bool            measureOverload;

    NS_NONNULL_ASSERT(connPtr != NULL);

    measureOverload = connPtr->poolPtr->wqueue.fullTimingEnabled;
    conn = (Ns_Conn *)connPtr;
    sockPtr = connPtr->sockPtr;

    assert(sockPtr != NULL);
    assert(sockPtr->reqPtr != NULL);

    /*
     * Make sure we update peer address with actual remote IP address
     */
    (void) Ns_ConnSetPeer(conn,
                          (struct sockaddr *)&(sockPtr->sa),
                          (struct sockaddr *)&(sockPtr->clientsa)
                          );

    /*
     * Get the request data from the reqPtr to ease life-time management in
     * connection threads. It would be probably sufficient to clear just the
     * request line, but we want to play it safe and clear everything.
     */
    connPtr->request = connPtr->reqPtr->request;
    memset(&(connPtr->reqPtr->request), 0, sizeof(struct Ns_Request));

    /*
      Ns_Log(Notice, "ConnRun connPtr %p req %s", (void*)connPtr, connPtr->request.line);
    */

    /*
     * Move connPtr->reqPtr->headers to connPtr->headers (named "req") for the
     * delivery thread and get a fresh or preallocated structure for the next
     * request in this connection thread.
     */
    {
        Ns_Set *preallocedHeaders = connPtr->headers;
        if (preallocedHeaders == NULL) {
            preallocedHeaders = NsHeaderSetGet(connPtr->reqPtr->headers->maxSize);
        } else {
#ifdef NS_SET_DSTRING
            Ns_Log(Ns_LogNsSetDebug, "SSS ConnRun REUSE %p '%s': size %lu/%lu "
                   "buffer %" PRITcl_Size "/%" PRITcl_Size,
                   (void*)preallocedHeaders, preallocedHeaders->name,
                   preallocedHeaders->size, preallocedHeaders->maxSize,
                   preallocedHeaders->data.length, preallocedHeaders->data.spaceAvl);
#endif
        }

        connPtr->headers = connPtr->reqPtr->headers;
        connPtr->reqPtr->headers = preallocedHeaders;
    }

    /*
     * Flag, that the connection is fully configured and we can use its
     * data.
     */
    connPtr->flags |= NS_CONN_CONFIGURED;
    connPtr->contentLength = connPtr->reqPtr->length;

    connPtr->nContentSent = 0u;
    connPtr->peerAborted = NS_FALSE;
    connPtr->responseStatus = 200;
    connPtr->responseLength = -1;  /* -1 == unknown (stream), 0 == zero bytes. */
    connPtr->recursionCount = 0;
    connPtr->auth = NULL;

    /*
     * keep == -1 means: Undecided, the default keep-alive rules are applied.
     */
    connPtr->keep = -1;

    servPtr = connPtr->poolPtr->servPtr;
    Ns_ConnSetCompression(conn, servPtr->compress.enable ? servPtr->compress.level : 0);
    connPtr->compress = -1;

    connPtr->outputEncoding = servPtr->encoding.outputEncoding;
    connPtr->urlEncoding = servPtr->encoding.urlEncoding;

    Tcl_InitHashTable(&connPtr->files, TCL_STRING_KEYS);

    memcpy(connPtr->idstr, "cns", 3u);
    (void)ns_uint64toa(&connPtr->idstr[3], (uint64_t)connPtr->id);

    if (connPtr->outputheaders == NULL) {
        connPtr->outputheaders = Ns_SetCreate(NS_SET_NAME_RESPONSE);
        connPtr->outputheaders->flags |= NS_SET_OPTION_NOCASE;
    }

    if (connPtr->request.version < 1.0) {
        conn->flags |= NS_CONN_SKIPHDRS;
    }
    //auth = Ns_SetIGet(connPtr->headers, "authorization");
    auth = sockPtr->extractedHeaderFields[NS_EXTRACTED_HEADER_AUTHORIZATION];

    if (auth != NULL) {
        NsParseAuth(connPtr, auth);
    }
    if ((conn->request.method != NULL) && STREQ(conn->request.method, "HEAD")) {
        conn->flags |= NS_CONN_SKIPBODY;
    }

    /*
     * Connection initialization is complete. Publish this transition.  before
     * invoking request-processing callbacks.
     */
    Ns_AtomicUint64StoreRelease(&connPtr->activeRunStart, 0u);
    Ns_AtomicUint64StoreRelease(&connPtr->activeWorkEnd, 0u);
    Ns_AtomicUint32StoreRelease(&connPtr->state, (uint32_t)NS_CONN_STATE_RUNNING);

    if (sockPtr->drvPtr->requestProc != NULL) {
        /*
         * Run the driver's private handler
         */
        Ns_GetTime(&connPtr->filterDoneTime);
        Ns_AtomicUint64StoreRelease(&connPtr->activeRunStart, (uint64_t)Ns_TimeToMicroseconds(&connPtr->filterDoneTime));
        processingStage = "driver request handler";
        status = (*sockPtr->drvPtr->requestProc)(sockPtr->drvPtr->arg, conn);

    } else if (connPtr->request.requestType == NS_REQUEST_TYPE_PROXY
               || connPtr->request.requestType == NS_REQUEST_TYPE_CONNECT
               ) {
        /*
         * Run proxy request
         */
        Ns_GetTime(&connPtr->filterDoneTime);
        Ns_AtomicUint64StoreRelease(&connPtr->activeRunStart, (uint64_t)Ns_TimeToMicroseconds(&connPtr->filterDoneTime));
        processingStage = "proxy request handler";
        status = NsConnRunProxyRequest((Ns_Conn *) connPtr);

    } else {
        /*
         * Run classical HTTP requests
         */
        processingStage = "pre-auth filters";
        status = NsRunFilters(conn, NS_FILTER_PRE_AUTH, NULL);

        Ns_GetTime(&connPtr->filterDoneTime);

        if (connPtr->sockPtr == NULL) {
            /*
             * If - for what-ever reason - a filter has closed the connection,
             * treat the result as NS_FILTER_RETURN. Other feedback to this
             * connection can not work anymore.
             */
            Ns_Log(Debug, "Preauth filter closed connection; cancel further request processing");
            status = NS_FILTER_RETURN;
        }

        if (status == NS_OK) {
            const char *authority = NULL;

            processingStage = "authorization";
            status = Ns_AuthorizeRequest(conn, &authority);

            switch (status) {
            case NS_OK:            NS_FALL_THROUGH; /* fall through */
            case NS_FILTER_BREAK:

                processingStage = "post-auth filters";
                status = NsRunFilters(conn, NS_FILTER_POST_AUTH, NULL);

                Ns_GetTime(&connPtr->filterDoneTime);
                if (status == NS_OK && (connPtr->sockPtr != NULL)) {
                    /*
                     * Run the actual request
                     */
                    Ns_AtomicUint64StoreRelease(&connPtr->activeRunStart, (uint64_t)Ns_TimeToMicroseconds(&connPtr->filterDoneTime));
                    processingStage = "request handler";
                    status = Ns_ConnRunRequest(conn);
                }
                break;

            case NS_FORBIDDEN:
                (void) Ns_ConnReturnForbidden(conn);
                break;

            case NS_UNAUTHORIZED:
                (void) Ns_ConnReturnUnauthorized(conn);
                break;

            case NS_FILTER_RETURN:
                /*
                 * The auth filter does not want us to run the request, it
                 * should have already provided a response for the request.
                 */
                break;

            case NS_ERROR:          NS_FALL_THROUGH; /* fall through */
            case NS_TIMEOUT:
                (void)Ns_ConnTryReturnInternalError(conn, status, "after authorize request");
                break;
            }
        } else if (status != NS_FILTER_RETURN) {
            /*
             * If not ok or filter_return, then the pre-auth filter caught
             * an error.  We are not going to proceed, but also we
             * can't count on the filter to have sent a response
             * back to the client.  So, send an error response.
             */
            (void)Ns_ConnTryReturnInternalError(conn, status, "after pre_auth filter");
            /*
             * Set the status so that NS_FILTER_TRACE can still run.
             */
            status = NS_FILTER_RETURN;
        }
    }

    /*
     * Update run time statistics to make these usable for traces (e.g. access log).
     */
    NsConnTimeStatsUpdate(conn);
    Ns_AtomicUint64StoreRelease(&connPtr->activeWorkEnd, (uint64_t)Ns_TimeToMicroseconds(&connPtr->runDoneTime));

    if (measureOverload) {
        timing.startedUs = PoolFullTimingNow();
    }
    if ((status == NS_OK) || (status == NS_FILTER_RETURN)) {
        status = NsRunFilters(conn, NS_FILTER_TRACE,
                              measureOverload ? &timing.slowestTraceFilter : NULL);
        if (measureOverload) {
            timing.traceFilterEndUs = PoolFullTimingNow();
        }
        if (status == NS_OK) {
            (void) NsRunFilters(conn, NS_FILTER_VOID_TRACE, NULL);
            if (measureOverload) {
                timing.voidTraceEndUs = PoolFullTimingNow();
            }
            /*
             * Run Server traces (e.g. writing access log entries)
             */
            NsRunTraces(conn);
        }
    } else {
        NsAddNslogEntry(sockPtr, connPtr->responseStatus, conn, NULL);

        /*
         * A client that goes away while the response is being sent makes
         * the request handler fail. This is routine (aborted downloads,
         * crawlers), so log it only at the request debug level. Every
         * other failure is kept at Notice, since it may be an application
         * error.
         */
        if (status == NS_ERROR && NsConnPeerAborted(connPtr)) {
            Ns_Log(Ns_LogRequestDebug,
                   "skipping NS_FILTER_TRACE: client disconnected during %s; "
                   "HTTP status %d; connection %s; URL %s",
                   processingStage,
                   connPtr->responseStatus,
                   connPtr->idstr,
                   connPtr->request.url);
        } else {
            Ns_Log(Notice,
                   "skipping NS_FILTER_TRACE: %s returned %s; "
                   "HTTP status %d; connection %s; URL %s",
                   processingStage,
                   Ns_ReturnCodeString(status),
                   connPtr->responseStatus,
                   connPtr->idstr,
                   connPtr->request.url);
        }
    }

    if (measureOverload) {
        timing.traceEndUs = PoolFullTimingNow();
        timing.responseStatus = connPtr->responseStatus;
        timing.viaWriter = (connPtr->flags & NS_CONN_SENT_VIA_WRITER) != 0u;
    }
    Ns_MutexLock(&connPtr->poolPtr->tqueue.lock);
    (void) Ns_DListDelete(&connPtr->poolPtr->inuse, connPtr);
    Ns_AtomicUint32StoreRelease(&connPtr->state, (uint32_t)NS_CONN_STATE_FINISHING);
    Ns_MutexUnlock(&connPtr->poolPtr->tqueue.lock);
    if (measureOverload) {
        timing.cleanupStartUs = PoolFullTimingNow();
    }

    /*
     * Perform various garbage collection tasks.  Note
     * the order is significant:  The driver freeProc could
     * possibly use Tcl and Tcl deallocate callbacks
     * could possibly access header and/or request data.
     */

    NsRunCleanups(conn);
    NsClsCleanup(connPtr);
    NsFreeConnInterp(connPtr);

    /*
     * A writer or an earlier close may already have returned the request
     * to the driver.  Only the driver checks for buffered input on reuse.
     */
    (void) Ns_ConnClose(conn);

    connPtr->reqPtr = NULL;

    /*
     * Deactivate stream writer, if defined
     */
    if (connPtr->fd != 0) {
        connPtr->fd = 0;
    }
    if (connPtr->strWriter != NULL) {
        void *wrPtr;

        NsWriterLock();
        /*
         * Avoid potential race conditions, so refetch inside the lock.
         */
        wrPtr = connPtr->strWriter;
        if (wrPtr != NULL) {
            NsWriterFinish(wrPtr);
            connPtr->strWriter = NULL;
        }
        NsWriterUnlock();
    }

    /*
     * Apply the configured compression-state lifetime policy before
     * returning this connection structure to the free list.
     */
    NsCompressStreamDone(
        &connPtr->cStream,
        servPtr->compress.statePolicy == NS_COMPRESS_STATE_RETAIN);

    /*
     * Free Structures
     */
    Ns_ConnClearQuery(conn);
    Ns_SetFree(connPtr->auth);
    connPtr->auth = NULL;

    Ns_SetTrunc(connPtr->outputheaders, 0);

    if (connPtr->request.line != NULL) {
        /*
         * reqPtr is freed by FreeRequest() in the driver.
         */
        Ns_ResetRequest(&connPtr->request);
        assert(connPtr->request.line == NULL);
    }
    if (connPtr->location != NULL) {
        ns_free_const(connPtr->location);
        connPtr->location = NULL;
    }

    if (connPtr->clientData != NULL) {
        ns_free(connPtr->clientData);
        connPtr->clientData = NULL;
    }

    if (measureOverload) {
        timing.cleanupEndUs = PoolFullTimingNow();
    }
    NsConnTimeStatsFinalize(conn);
    if (measureOverload) {
        LogPoolFullTiming(connPtr, &timing);
    }
}


/*
 *----------------------------------------------------------------------
 *
 * PoolFullTimingNow --
 *
 *      Read the monotonic clock for measuring elapsed overload timings.
 *
 * Results:
 *      The current monotonic time in microseconds, or zero on failure.
 *
 * Side effects:
 *      May set the socket error on clock failure.
 *
 *----------------------------------------------------------------------
 */

static int64_t
PoolFullTimingNow(void)
{
    Ns_Time now;

    return NsGetMonotonicTime(&now) ? Ns_TimeToMicroseconds(&now) : 0;
}


/*
 *----------------------------------------------------------------------
 *
 * LogPoolFullTiming --
 *
 *      Report a slow completion whose trace and cleanup work overlaps a
 *      rate-limited pool-full event. The caller still owns the connection
 *      slot. The diagnostic write occurs after the measured interval and
 *      outside the pool locks.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      May consume one entry from the event's diagnostic budget and write
 *      a system log record.
 *
 *----------------------------------------------------------------------
 */

static void
LogPoolFullTiming(const Conn *connPtr, const PoolFullTiming *timingPtr)
{
    ConnPool *poolPtr = connPtr->poolPtr;
    int64_t   postWorkUs = timingPtr->cleanupEndUs - timingPtr->startedUs;
    Ns_Time   eventAt = {0, 0};

    if (timingPtr->startedUs == 0 || timingPtr->traceEndUs < timingPtr->startedUs
        || timingPtr->cleanupStartUs < timingPtr->traceEndUs
        || timingPtr->cleanupEndUs < timingPtr->cleanupStartUs
        || postWorkUs < NS_POOL_FULL_TIMING_MIN_US) {
        return;
    }

    Ns_MutexLock(&poolPtr->wqueue.lock);
    if (poolPtr->wqueue.fullTimingStartUs > 0
        && timingPtr->cleanupEndUs >= poolPtr->wqueue.fullTimingStartUs
        && timingPtr->startedUs - poolPtr->wqueue.fullTimingStartUs <= NS_POOL_FULL_TIMING_WINDOW_US
        && poolPtr->wqueue.fullTimingCount < NS_POOL_FULL_TIMING_MAX) {
        ++poolPtr->wqueue.fullTimingCount;
        eventAt = poolPtr->wqueue.fullNoticeTime;
    }
    Ns_MutexUnlock(&poolPtr->wqueue.lock);

    if (eventAt.sec != 0) {
        int64_t traceUs = timingPtr->traceEndUs - timingPtr->startedUs;
        int64_t traceFilterUs = timingPtr->traceFilterEndUs > 0
            ? timingPtr->traceFilterEndUs - timingPtr->startedUs : 0;
        int64_t voidTraceUs = timingPtr->voidTraceEndUs > 0 && timingPtr->traceFilterEndUs > 0
            ? timingPtr->voidTraceEndUs - timingPtr->traceFilterEndUs : 0;
        int64_t serverTraceUs = timingPtr->voidTraceEndUs > 0
            ? timingPtr->traceEndUs - timingPtr->voidTraceEndUs : 0;

        Ns_Log(Notice, "pool-full timing: " CONN_LOG_IDENTIFIER_FORMAT
               " event=" NS_TIME_FMT " driver=%s status=%d writer=%d"
               " queue_us=%" PRId64 " filter_us=%" PRId64 " run_us=%" PRId64
               " post_work_us=%" PRId64 " trace_us=%" PRId64 " trace_filter_us=%" PRId64
               " void_trace_us=%" PRId64 " server_trace_us=%" PRId64
               " slowest_trace_filter_index=%" PRIuz " slowest_trace_filter_us=%" PRId64
               " cleanup_us=%" PRId64,
               poolPtr->servPtr->server, NsPoolName(poolPtr->pool),
               connPtr->logThreadId, connPtr->id, (int64_t)eventAt.sec, eventAt.usec,
               connPtr->drvPtr->threadName, timingPtr->responseStatus, timingPtr->viaWriter ? 1 : 0,
               Ns_TimeToMicroseconds(&connPtr->queueTimeSpan),
               Ns_TimeToMicroseconds(&connPtr->filterTimeSpan),
               Ns_TimeToMicroseconds(&connPtr->runTimeSpan),
               postWorkUs, traceUs, traceFilterUs, voidTraceUs, serverTraceUs,
               timingPtr->slowestTraceFilter.index, timingPtr->slowestTraceFilter.durationUs,
               timingPtr->cleanupEndUs - timingPtr->cleanupStartUs);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * CreateConnThread --
 *
 *      Create a connection thread.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      New thread.
 *
 *----------------------------------------------------------------------
 */

static void
CreateConnThread(ConnPool *poolPtr, const ConnThreadCreateLog *logPtr)
{
    Ns_Thread      thread;
    ConnThreadArg *argPtr = NULL;
    int            i;

#if !defined(NDEBUG)
    { const char *threadName = Ns_ThreadGetName();
      assert(strncmp("-driver:", threadName, 8u) == 0
             || strncmp("-main", threadName, 5u) == 0
             || strncmp("-spooler", threadName, 8u) == 0
             || strncmp("-service-", threadName, 9u) == 0
             );
    }
#endif

    NS_NONNULL_ASSERT(poolPtr != NULL);

    /*
     * Get first free connection thread slot; selecting a slot and
     * occupying it has to be done under a mutex lock, since we do not
     * want someone else to pick the same. We are competing
     * potentially against driver/spooler threads and the main thread.
     *
     * TODO: Maybe we could do better than the linear search, but the queue
     * is usually short...
     */
    Ns_MutexLock(&poolPtr->tqueue.lock);
    /* The reservation limits concurrency. Slot capacity is immutable. */
    for (i = 0; likely(i < poolPtr->wqueue.maxconns); i++) {
        if (Ns_AtomicUint32LoadAcquire(&poolPtr->tqueue.args[i].state) == connThread_free) {
            argPtr = &(poolPtr->tqueue.args[i]);
            break;
        }
    }
    if (likely(argPtr != NULL)) {
        Ns_AtomicUint32StoreRelaxed(&argPtr->state, connThread_initial);
        poolPtr->stats.connthreads++;
        Ns_MutexUnlock(&poolPtr->tqueue.lock);

        /* Ns_Log(Notice, "CreateConnThread use thread slot [%d]", i);*/

        argPtr->poolPtr = poolPtr;
        argPtr->connPtr = NULL;
        argPtr->nextPtr = NULL;

        if (logPtr != NULL) {
            LogConnThreadCreate(poolPtr, logPtr);
        }
        Ns_ThreadCreate(NsConnThread, argPtr, 0, &thread);
    } else {
        Ns_MutexUnlock(&poolPtr->tqueue.lock);

        /*
         * A reservation counts as a live worker in NsWaitServer. Roll it
         * back under the same locks as worker exit and wake the waiter.
         */
        Ns_MutexLock(&poolPtr->servPtr->pools.lock);
        Ns_MutexLock(&poolPtr->threads.lock);
        poolPtr->threads.current--;
        poolPtr->threads.creating--;
        Ns_MutexUnlock(&poolPtr->threads.lock);
        if (Ns_AtomicUint32LoadAcquire(&poolPtr->servPtr->pools.shutdown) != 0u) {
            Ns_CondSignal(&poolPtr->wqueue.cond);
        }
        Ns_MutexUnlock(&poolPtr->servPtr->pools.lock);

        Ns_Log(Debug, "Cannot create additional connection thread in pool '%s', "
               "no free slot among %d allocated slots", poolPtr->pool, i);
    }
}


/*
 *----------------------------------------------------------------------
 *
 * AppendPhaseDuration --
 *
 *      Append a named duration in seconds from two microsecond timestamps.
 *      Clamp a negative duration to zero.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Appends a key and value to listObj.
 *
 *----------------------------------------------------------------------
 */
static void
AppendPhaseDuration(Tcl_Obj *listObj, NsAtomId name, uint64_t start, uint64_t end)
{
    uint64_t elapsed = end >= start ? end - start : 0u;
    Ns_Time  duration = {
        (time_t)(elapsed / UINT64_C(1000000)),
        (long)(elapsed % UINT64_C(1000000))
    };

    Tcl_DString value;

    Tcl_DStringInit(&value);
    Ns_DStringAppendTime(&value, &duration);
    Tcl_ListObjAppendElement(NULL, listObj, NsAtomObj(name));
    Tcl_ListObjAppendElement(NULL, listObj, Tcl_NewStringObj(value.string, value.length));
    Tcl_DStringFree(&value);
}

/*
 *----------------------------------------------------------------------
 *
 * AppendActiveTimings --
 *
 *      Append the current phase and partial queue, filter, and run durations
 *      for an active request. The caller holds the pool thread-queue lock.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Appends a timing dictionary to dsPtr.
 *
 *----------------------------------------------------------------------
 */
static void
AppendActiveTimings(Tcl_DString *dsPtr, Conn *connPtr)
{
    /*
     * Dequeue time is published with the running state. The worker publishes
     * the later boundaries separately while the request is visible.
     */
    uint64_t workEnd = Ns_AtomicUint64LoadAcquire(&connPtr->activeWorkEnd);
    uint64_t runStart = Ns_AtomicUint64LoadAcquire(&connPtr->activeRunStart);
    uint64_t dequeued = (uint64_t)Ns_TimeToMicroseconds(&connPtr->requestDequeueTime);
    uint64_t queued = (uint64_t)Ns_TimeToMicroseconds(&connPtr->requestQueueTime);
    uint64_t end, filterEnd;
    Ns_Time  now;
    Tcl_Obj *timingList = Tcl_NewListObj(0, NULL);

    Ns_GetTime(&now);
    end = workEnd != 0u ? workEnd : (uint64_t)Ns_TimeToMicroseconds(&now);
    filterEnd = runStart != 0u ? runStart : end;

    Tcl_ListObjAppendElement(NULL, timingList, NsAtomObj(NS_ATOM_phase));
    Tcl_ListObjAppendElement(NULL, timingList, NsAtomObj(workEnd != 0u ? NS_ATOM_finishing
                            : runStart != 0u ? NS_ATOM_run : NS_ATOM_filter));
    AppendPhaseDuration(timingList, NS_ATOM_queue, queued, dequeued);
    AppendPhaseDuration(timingList, NS_ATOM_filter, dequeued, filterEnd);
    if (runStart != 0u) {
        AppendPhaseDuration(timingList, NS_ATOM_run, runStart, end);
    } else {
        Tcl_ListObjAppendElement(NULL, timingList, NsAtomObj(NS_ATOM_run));
        Tcl_ListObjAppendElement(NULL, timingList, NsAtomObj(NS_ATOM_EMPTY));
    }
    Tcl_DStringAppendElement(dsPtr, Tcl_GetString(timingList));
    Tcl_DecrRefCount(timingList);
}

/*
 *----------------------------------------------------------------------
 *
 * AppendConn --
 *
 *      Append connection data to a Tcl_DString.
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
AppendConn(Tcl_DString *dsPtr, Conn *connPtr, NsConnState state, bool checkforproxy, bool logidentifier, bool timings)
{
    Ns_Time now, diff;

    NS_NONNULL_ASSERT(dsPtr != NULL);

    /*
     * The caller protects connection lifetime with the appropriate queue lock.
     * Request metadata is inspected only in RUNNING, after initialization has
     * been published. The FINISHING transition takes tqueue.lock before cleanup,
     * allowing existing readers to complete before metadata is released.
     * Other states retain the same record layout using placeholders.
     */
    if (connPtr != NULL) {
        NsAtomId stateAtom =
            state == NS_CONN_STATE_QUEUED ? NS_ATOM_queued
            : state == NS_CONN_STATE_PREPARING ? NS_ATOM_preparing
            : state == NS_CONN_STATE_RUNNING ? NS_ATOM_running
            : state == NS_CONN_STATE_FINISHING ? NS_ATOM_finishing
            : NS_ATOM_unknown;

        Tcl_DStringStartSublist(dsPtr);

        if (state == NS_CONN_STATE_RUNNING) {
            const char *p;

            Tcl_DStringAppendElement(dsPtr, connPtr->idstr);

            if (checkforproxy) {
                /*
                 * The user requested explicitly for "checkforproxy", so only
                 * return the proxy value.
                 */
                p = Ns_ConnForwardedPeerAddr((const Ns_Conn *)connPtr);
            } else {
                p = Ns_ConnConfiguredPeerAddr((const Ns_Conn *)connPtr);
            }
            Tcl_DStringAppendElement(dsPtr, p);
        } else {
            Ns_DStringAppendAtom(dsPtr, NS_ATOM_unknown);  /* id */
            Tcl_DStringAppend(dsPtr, " ", 1);
            Ns_DStringAppendAtom(dsPtr, NS_ATOM_unknown);  /* peer */
        }

        Tcl_DStringAppend(dsPtr, " ", 1);
        Ns_DStringAppendAtom(dsPtr, stateAtom);

        if (state == NS_CONN_STATE_RUNNING
            && connPtr->request.line != NULL) {
            Tcl_DStringAppendElement(dsPtr, (connPtr->request.method != NULL) ? connPtr->request.method : "?");
            Tcl_DStringAppendElement(dsPtr, (connPtr->request.url    != NULL) ? connPtr->request.url : "?");
        } else {
            Tcl_DStringAppend(dsPtr, " ", 1);
            Ns_DStringAppendAtom(dsPtr, NS_ATOM_unknown);
            Tcl_DStringAppend(dsPtr, " ", 1);
            Ns_DStringAppendAtom(dsPtr, NS_ATOM_unknown);
        }
        Ns_GetTime(&now);
        Ns_DiffTime(&now, &connPtr->requestQueueTime, &diff);
        Tcl_DStringAppend(dsPtr, " ", 1);
        Ns_DStringAppendTime(dsPtr, &diff);
        Ns_DStringPrintf(dsPtr, " %" PRIuz, connPtr->nContentSent);

        if (logidentifier) {
            char            identifier[NS_THREAD_NAMESIZE];
            const ConnPool *poolPtr = connPtr->poolPtr;
            int             length = snprintf(identifier, sizeof(identifier), CONN_LOG_IDENTIFIER_FORMAT,
                                              poolPtr->servPtr->server, NsPoolName(poolPtr->pool),
                                              connPtr->logThreadId, connPtr->id);
            
            Tcl_DStringAppendElement(dsPtr, length > 0 && (size_t)length < sizeof(identifier)
                                     ? identifier : NS_EMPTY_STRING);
        }

        if (timings) {
            AppendActiveTimings(dsPtr, connPtr);
        }
        Tcl_DStringEndSublist(dsPtr);
    } else {
        Tcl_DStringAppendElement(dsPtr, NS_EMPTY_STRING);
    }
}


/*
 *----------------------------------------------------------------------
 *
 * AppendConnList --
 *
 *      Append list of connection data to a Tcl_DString.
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
AppendConnList(Tcl_DString *dsPtr, Conn *firstPtr, NsConnState state, bool checkforproxy, bool logidentifier, bool timings)
{
    NS_NONNULL_ASSERT(dsPtr != NULL);

    while (firstPtr != NULL) {
        AppendConn(dsPtr, firstPtr, state, checkforproxy, logidentifier, timings);
        firstPtr = firstPtr->nextPtr;
    }
}

/*
 * Local Variables:
 * mode: c
 * c-basic-offset: 4
 * fill-column: 78
 * indent-tabs-mode: nil
 * End:
 */
