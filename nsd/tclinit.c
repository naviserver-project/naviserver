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
 * tclinit.c --
 *
 *      Initialization and resource management routines for Tcl.
 */

#include "nsd.h"

/*
 * The following structure maintains interp trace callbacks.
 */

typedef struct TclTrace {
    struct TclTrace    *nextPtr;
    struct TclTrace    *prevPtr;
    Ns_TclTraceProc    *proc;
    const void         *arg;
    Ns_TclTraceType     when;
} TclTrace;

/*
 * The following structure maintains procs to call during interp garbage
 * collection.  Unlike traces, these callbacks are one-shot events
 * registered during normal Tcl script evaluation. The callbacks are
 * invoked in FIFO order (LIFO would probably have been better). In
 * practice this API is rarely used. Instead, more specific garbage
 * collection schemes are used; see the "ns_cleanup" script in init.tcl
 * for examples.
 */

typedef struct Defer {
    struct Defer    *nextPtr;
    Ns_TclDeferProc *proc;
    void            *arg;
} Defer;

/*
 * The following structure maintains scripts to execute when the
 * connection is closed.  The scripts are invoked in LIFO order.
 */

typedef struct AtClose {
    struct AtClose *nextPtr;
    Tcl_Obj        *objPtr;
} AtClose;

static Ns_ObjvTable traceWhen[] = {
    {"allocate",   (unsigned int)NS_TCL_TRACE_ALLOCATE},
    {"create",     (unsigned int)NS_TCL_TRACE_CREATE},
    {"deallocate", (unsigned int)NS_TCL_TRACE_DEALLOCATE},
    {"delete",     (unsigned int)NS_TCL_TRACE_DELETE},
    {"freeconn",   (unsigned int)NS_TCL_TRACE_FREECONN},
    {"getconn",    (unsigned int)NS_TCL_TRACE_GETCONN},
    {"idle",       (unsigned int)NS_TCL_TRACE_IDLE},
    {NULL,         (unsigned int)0}
};


/*
 * Static functions defined in this file.
 */

static NsInterp *PopInterp(const NsServer *servPtr, Tcl_Interp *interp)
    NS_GNUC_RETURNS_NONNULL;

static void PushInterp(NsInterp *itPtr)
    NS_GNUC_NONNULL(1);

static Tcl_HashEntry *GetCacheEntry(const NsServer *servPtr)
    NS_GNUC_RETURNS_NONNULL;

static Tcl_Interp *CreateInterp(NsInterp **itPtrPtr, const NsServer *servPtr)
    NS_GNUC_NONNULL(1)
    NS_GNUC_RETURNS_NONNULL;

static NsInterp *NewInterpData(Tcl_Interp *interp, const NsServer *servPtr)
    NS_GNUC_NONNULL(1);

static int UpdateInterp(NsInterp *itPtr)
    NS_GNUC_NONNULL(1);

static void RunTraces(NsInterp *itPtr, Ns_TclTraceType why)
    NS_GNUC_NONNULL(1);

static void LogTrace(const NsInterp *itPtr, const TclTrace *tracePtr, Ns_TclTraceType why)
    NS_GNUC_NONNULL(1,2);

static void LogErrorInTrace(const NsInterp *itPtr, const char *context, Ns_TclTraceType why)
    NS_GNUC_NONNULL(1);

#ifdef NS_WITH_DEPRECATED
static Ns_ReturnCode RegisterAt(Ns_TclTraceProc *proc, const void *arg, Ns_TclTraceType when)
    NS_GNUC_NONNULL(1);
#endif

static const char *GetTraceLabel(unsigned int traceWhy);

static Tcl_InterpDeleteProc FreeInterpData;
static Ns_TlsCleanup DeleteInterps;
static Ns_ServerInitProc ConfigServerTcl;

static int ICtlAddTrace(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,  Ns_TclTraceType when);

static TCL_OBJCMDPROC_T ICtlAddModuleObjCmd;
static TCL_OBJCMDPROC_T ICtlCleanupObjCmd;
static TCL_OBJCMDPROC_T ICtlEpochObjCmd;
static TCL_OBJCMDPROC_T ICtlGetModulesObjCmd;
static TCL_OBJCMDPROC_T ICtlGetObjCmd;
static TCL_OBJCMDPROC_T ICtlGetTracesObjCmd;
static TCL_OBJCMDPROC_T ICtlMarkForDeleteObjCmd;
#ifdef NS_WITH_DEPRECATED
static TCL_OBJCMDPROC_T ICtlOnCleanupObjCmd;
static TCL_OBJCMDPROC_T ICtlOnCreateObjCmd;
static TCL_OBJCMDPROC_T ICtlOnDeleteObjCmd;
#endif
static TCL_OBJCMDPROC_T ICtlRunTracesObjCmd;
static TCL_OBJCMDPROC_T ICtlSaveObjCmd;
static TCL_OBJCMDPROC_T ICtlTraceObjCmd;
static TCL_OBJCMDPROC_T ICtlUpdateObjCmd;

/*
 * Static variables defined in this file.
 */

static Ns_Tls tls;  /* Slot for per-thread Tcl interp cache. */

static Ns_Mutex updateLock = NULL;
static int concurrentUpdates = 0;
static int maxConcurrentUpdates = 1000;

static Ns_Mutex interpLock = NULL;
static bool concurrent_interp_create = NS_FALSE;

const Tcl_ObjType *NS_intTypePtr = NULL;
static Ns_Cs popInterpCsLock;

static const char *
GetTraceLabel(unsigned int traceWhy) {
    unsigned int i = 0u;
    const char  *result = "none";

    while (traceWhen[i].key != NULL) {
        if (traceWhen[i].value == traceWhy) {
            result = traceWhen[i].key;
            break;
        }
        i++;
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * Nsd_Init --
 *
 *      Init routine called when libnsd is loaded via the Tcl
 *      load command.
 *
 * Results:
 *      Always TCL_OK.
 *
 * Side effects:
 *      See Ns_TclInit.
 *
 *----------------------------------------------------------------------
 */

int
Nsd_Init(Tcl_Interp *interp)
{
    NS_NONNULL_ASSERT(interp != NULL);

    return Ns_TclInit(interp);
}


/*
 *----------------------------------------------------------------------
 *
 * NsConfigTcl --
 *
 *      Allow configuration of Tcl-specific parameters via the configuration file.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Setting static configuration variable.
 *
 *----------------------------------------------------------------------
 */

void
NsConfigTcl(void)
{
    concurrent_interp_create = Ns_ConfigBool(NS_GLOBAL_CONFIG_PARAMETERS, "concurrentinterpcreate",
#ifdef NS_TCL_PRE86
                                             NS_FALSE
#else
                                             NS_TRUE
#endif
                                             );
    maxConcurrentUpdates = Ns_ConfigIntRange(NS_GLOBAL_CONFIG_PARAMETERS, "maxconcurrentupdates", 1000, 1, INT_MAX);
}


/*
 *----------------------------------------------------------------------
 *
 * NsInitTcl --
 *
 *      Initialize the Tcl interp interface.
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
NsInitTcl(void)
{
    Ns_MutexInit(&interpLock);
    Ns_MutexSetName(&interpLock, "interp");

    Ns_MutexInit(&updateLock);
    Ns_MutexSetName(&updateLock, "update");

    Ns_CsInit(&popInterpCsLock);
    /*
     * Allocate the thread storage slot for the table of interps
     * per-thread. At thread exit, DeleteInterps will be called
     * to free any interps remaining on the thread cache.
     */

    Ns_TlsAlloc(&tls, DeleteInterps);

    NsRegisterServerInit(ConfigServerTcl);
}

static Ns_ReturnCode
ConfigServerTcl(const char *server)
{
    NsServer   *servPtr;
    Ns_ReturnCode result;

    NS_NONNULL_ASSERT(server != NULL);

    servPtr = NsGetServer(server);

    if (unlikely(servPtr == NULL)) {
        Ns_Log(Warning, "Could configure Tcl; server '%s' unknown", server);
        result = NS_ERROR;

    } else {
        const char *section, *p, *initFileString;
        TCL_SIZE_T  n;
        Ns_Set     *set = NULL;
        const char *defaultInitFile = "bin/init.tcl";

        Ns_ThreadSetName("-main:%s-", server);

        section = Ns_ConfigSectionPath(&set, server, NULL, "tcl", NS_SENTINEL);

        servPtr->tcl.library = Ns_ConfigFilename(section, "library", 7, nsconf.home, "modules/tcl",
                                                 NS_TRUE, NS_TRUE);
        if (!Ns_HomePathExists("bin", "init.tcl", NS_SENTINEL)
            && Ns_HomePathExists("nsd", "init.tcl", NS_SENTINEL)) {
            /*
             * Support running an uninstalled nsd directly from the
             * NaviServer source tree.
             */
            defaultInitFile = "nsd/init.tcl";
        }

        initFileString = Ns_ConfigFilename(section, "initfile", 8,
                                           nsconf.home, defaultInitFile,
                                           NS_TRUE, NS_FALSE);
        servPtr->tcl.initfile = Tcl_NewStringObj(initFileString, TCL_INDEX_NONE);

        Tcl_IncrRefCount(servPtr->tcl.initfile);
        ns_free_const(initFileString);

        Tcl_DStringInit(&servPtr->tcl.modules);

        Ns_RWLockInit(&servPtr->tcl.lock);
        Ns_RWLockSetName2(&servPtr->tcl.lock, "rw:tcl", server);

        Ns_RWLockInit(&servPtr->tcl.cachelock);
        Ns_RWLockSetName2(&servPtr->tcl.cachelock, "ns:tcl.cache", server);

        Tcl_InitHashTable(&servPtr->tcl.caches, TCL_STRING_KEYS);
        Tcl_InitHashTable(&servPtr->tcl.runTable, TCL_STRING_KEYS);
        Tcl_InitHashTable(&servPtr->tcl.synch.mutexTable, TCL_STRING_KEYS);
        Tcl_InitHashTable(&servPtr->tcl.synch.csTable, TCL_STRING_KEYS);
        Tcl_InitHashTable(&servPtr->tcl.synch.semaTable, TCL_STRING_KEYS);
        Tcl_InitHashTable(&servPtr->tcl.synch.condTable, TCL_STRING_KEYS);
        Tcl_InitHashTable(&servPtr->tcl.synch.rwTable, TCL_STRING_KEYS);

        Tcl_InitHashTable(&servPtr->vhost.logfileTable, TCL_STRING_KEYS);
        Ns_MutexInit(&servPtr->vhost.logMutex);
        Ns_MutexSetName2(&servPtr->vhost.logMutex, "log", servPtr->server);

        servPtr->nsv.rwlocks = Ns_ConfigBool(section, "nsvrwlocks", NS_TRUE);
        servPtr->nsv.nbuckets = Ns_ConfigIntRange(section, "nsvbuckets", 8, 1, INT_MAX);
        servPtr->nsv.buckets = NsTclCreateBuckets(servPtr, servPtr->nsv.nbuckets);

        /*
         * Initialize the list of connection headers to log for Tcl errors.
         */

        p = Ns_NullIfEmpty(Ns_ConfigString(section, "errorlogheaders", ""));
        if (p != NULL
            && Tcl_SplitList(NULL, p, &n, &servPtr->tcl.errorLogHeaders) != TCL_OK) {
            Ns_Log(Error, "config: errorlogheaders is not a list: %s", p);
        }
        /*
         * The string in servPtr->tcl.errorLogHeaders should be freed with
         * Tcl_Free() in case the server is reconfigured or deleted.
         *
         * Initialize the Tcl detached channel support.
         */

        Tcl_InitHashTable(&servPtr->chans.table, TCL_STRING_KEYS);
        Ns_MutexInit(&servPtr->chans.lock);
        Ns_MutexSetName2(&servPtr->chans.lock, "nstcl:chans", server);

        Tcl_InitHashTable(&servPtr->connchans.table, TCL_STRING_KEYS);
        Ns_RWLockInit(&servPtr->connchans.lock);
        Ns_RWLockSetName2(&servPtr->connchans.lock, "nstcl:connchans", server);
        //Ns_MutexInit(&servPtr->connchans.wlock);
        //Ns_MutexSetName2(&servPtr->connchans.wlock, "nstcl:connchans-w", server);

        Tcl_InitHashTable(&servPtr->hosts, TCL_STRING_KEYS);

        result = NS_OK;
        Ns_ThreadSetName("-main-");
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_TclCreateInterp --
 *
 *      Create a new interp with basic commands.
 *
 * Results:
 *      Pointer to new interp.
 *
 * Side effects:
 *      Depends on Tcl library init scripts.
 *
 *----------------------------------------------------------------------
 */

Tcl_Interp *
Ns_TclCreateInterp(void)
{
    return NsTclAllocateInterp(NULL);
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_TclInit --
 *
 *      Initialize the given interp with basic commands.
 *
 * Results:
 *      Always TCL_OK.
 *
 * Side effects:
 *      Depends on Tcl library init scripts.
 *
 *----------------------------------------------------------------------
 */

int
Ns_TclInit(Tcl_Interp *interp)
{
    NS_NONNULL_ASSERT(interp != NULL);

    /*
     * Associate the interp data with the current interpreter.
     */
    (void)NewInterpData(interp, NULL);

    return TCL_OK;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_TclEval --
 *
 *      Execute a Tcl script in the context of the given server.
 *
 * Results:
 *      NaviServer result code. String result or error placed in dsPtr if
 *      dsPtr is not NULL.
 *
 * Side effects:
 *      Tcl interp may be allocated, initialized and cached if none
 *      available.
 *
 *----------------------------------------------------------------------
 */

Ns_ReturnCode
Ns_TclEval(Tcl_DString *dsPtr, const char *server, const char *script)
{
    Tcl_Interp   *interp;
    Ns_ReturnCode status = NS_ERROR;

    NS_NONNULL_ASSERT(script != NULL);

    interp = Ns_TclAllocateInterp(server);
    if (interp != NULL) {
        const char *result;

        if (Tcl_EvalEx(interp, script, TCL_INDEX_NONE, 0) != TCL_OK) {
            result = Ns_TclLogErrorInfo(interp, NULL);
        } else {
            result = Tcl_GetStringResult(interp);
            status = NS_OK;
        }
        if (dsPtr != NULL) {
            Tcl_DStringAppend(dsPtr, result, TCL_INDEX_NONE);
        }
        Ns_TclDeAllocateInterp(interp);
    }
    return status;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_TclAllocateInterp, NsTclAllocateInterp --
 *
 *      Return a pre-initialized interp for the given server or create
 *      a new one and cache it for the current thread.
 *
 * Results:
 *      Pointer to Tcl_Interp or NULL if invalid server.
 *
 * Side effects:
 *      May invoke alloc and create traces.
 *
 *----------------------------------------------------------------------
 */

Tcl_Interp *
Ns_TclAllocateInterp(const char *server)
{
    Tcl_Interp     *result = NULL;

    /*
     * Verify the server.  NULL (i.e., no server) is valid but
     * a non-null, unknown server is an error.
     */
    if (server == NULL) {
        result = PopInterp(NULL, NULL)->interp;

    } else {
        const NsServer  *servPtr = NsGetServer(server);

        if (likely( servPtr != NULL) ) {
            result = PopInterp(servPtr, NULL)->interp;
        }
    }

    return result;
}

Tcl_Interp *
NsTclAllocateInterp(const NsServer *servPtr)
{
    const NsInterp *itPtr = PopInterp(servPtr, NULL);

    return itPtr->interp;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_TclDeAllocateInterp --
 *
 *      Return an interp to the per-thread cache.  If the interp is
 *      associated with a connection, simply adjust the refcnt as
 *      cleanup will occur later when the connection closes.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      See notes on garbage collection in PushInterp.
 *
 *----------------------------------------------------------------------
 */

void
Ns_TclDeAllocateInterp(Tcl_Interp *interp)
{
    NsInterp *itPtr;

    NS_NONNULL_ASSERT(interp != NULL);

    itPtr = NsGetInterpData(interp);
    if (itPtr == NULL) {
        Ns_Log(Bug, "Ns_TclDeAllocateInterp: no interp data");
        Tcl_DeleteInterp(interp);
    } else if (itPtr->conn == NULL) {
        PushInterp(itPtr);
    } else {
        itPtr->refcnt--;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * NsIdleCallback --
 *
 *      Callback called, when the server is idle. This is called by
 *      NsConnThread() when a job finished and there s nothing urgent to do.
 *      In such cases, it runs the Tcl callbacks registered via
 *      NS_TCL_TRACE_IDLE.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Interp may be allocated, initialized and cached.
 *
 *----------------------------------------------------------------------
 */
void
NsIdleCallback(NsServer *servPtr)
{
    NsInterp *itPtr;

    NS_NONNULL_ASSERT(servPtr != NULL);

    itPtr = PopInterp(servPtr, NULL);
    itPtr->nsconn.flags = 0u;
    RunTraces(itPtr, NS_TCL_TRACE_IDLE);
    PushInterp(itPtr);
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_GetConnInterp --
 *
 *      Get an interp for the given connection.  The interp will be
 *      automatically cleaned up at the end of the connection via a
 *      call to NsFreeConnInterp().
 *
 * Results:
 *      Pointer to Tcl_interp.
 *
 * Side effects:
 *      Interp may be allocated, initialized and cached. Interp traces
 *      may run.
 *
 *----------------------------------------------------------------------
 */

Tcl_Interp *
Ns_GetConnInterp(Ns_Conn *conn)
{
    Conn     *connPtr;
    NsInterp *itPtr;

    NS_NONNULL_ASSERT(conn != NULL);
    connPtr = (Conn *) conn;

    if (connPtr->itPtr == NULL) {
        itPtr = PopInterp(connPtr->poolPtr->servPtr, NULL);
        itPtr->conn = conn;
        itPtr->nsconn.flags = 0u;
        connPtr->itPtr = itPtr;
        RunTraces(itPtr, NS_TCL_TRACE_GETCONN);
    }
    return connPtr->itPtr->interp;
}

#ifdef NS_WITH_DEPRECATED
/*
 *----------------------------------------------------------------------
 *
 * Ns_FreeConnInterp --
 *
 *      Deprecated.  See: NsFreeConnInterp.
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
Ns_FreeConnInterp(Ns_Conn *UNUSED(conn))
{
    return;
}
#endif


/*
 *----------------------------------------------------------------------
 *
 * Ns_TclGetConn --
 *
 *      Get the Ns_Conn structure associated with an interp.
 *
 * Results:
 *      Pointer to Ns_Conn or NULL.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

Ns_Conn *
Ns_TclGetConn(Tcl_Interp *interp)
{
    const NsInterp *itPtr;

    NS_NONNULL_ASSERT(interp != NULL);

    itPtr = NsGetInterpData(interp);
    return ((itPtr != NULL) ? itPtr->conn : NULL);
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_TclDestroyInterp --
 *
 *      Delete an interp.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Depends on delete traces, if any.
 *
 *----------------------------------------------------------------------
 */

void
Ns_TclDestroyInterp(Tcl_Interp *interp)
{
    NsInterp *itPtr;

    NS_NONNULL_ASSERT(interp != NULL);

    itPtr = NsGetInterpData(interp);
    /*
     * If this is a NaviServer interp, clean it up
     */

    if (itPtr != NULL) {
        Tcl_HashTable *tablePtr = Ns_TlsGet(&tls);

        /*
         * Run traces (behaves gracefully, if there is no server
         * associated).
         */
        RunTraces(itPtr, NS_TCL_TRACE_DELETE);

        /*
         * During shutdown, don't fetch entries via GetCacheEntry(),
         * since this function might create new cache entries. Note,
         * that the thread local cache table might contain as well
         * entries with itPtr->servPtr == NULL.
         */
        if (tablePtr != NULL) {
            int ignored;
            Tcl_HashEntry *hPtr;

            /*
             * Make sure to delete the entry in the thread local cache to
             * avoid double frees in DeleteInterps()
             */

            hPtr = Tcl_CreateHashEntry(tablePtr, (char *)itPtr->servPtr, &ignored);
            Tcl_SetHashValue(hPtr, NULL);
        }
    }

    /*
     * All other cleanup, including the NsInterp data, if any, will
     * be handled by Tcl's normal delete mechanisms.
     */

    Tcl_DeleteInterp(interp);
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_TclMarkForDelete --
 *
 *      Mark the interp to be deleted after next cleanup.  This routine
 *      is useful for destroy interps after they've been modified in
 *      weird ways, e.g., by the TclPro debugger.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Interp will be deleted on next de-allocate.
 *
 *----------------------------------------------------------------------
 */

void
Ns_TclMarkForDelete(Tcl_Interp *interp)
{
    NsInterp *itPtr;

    NS_NONNULL_ASSERT(interp != NULL);

    itPtr = NsGetInterpData(interp);
    if (itPtr != NULL) {
        itPtr->deleteInterp = NS_TRUE;
    }
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_TclRegisterTrace --
 *
 *      Add an interp trace.  Traces are called in FIFO order.  Valid
 *      traces are: NS_TCL_TRACE... CREATE, DELETE, ALLOCATE,
 *      DEALLOCATE, GETCONN, and FREECONN.
 *
 * Results:
 *      NS_OK if called with a non-NULL server before startup has
 *      completed, NS_ERROR otherwise.
 *
 * Side effects:
 *      CREATE and ALLOCATE traces are run immediately in the current
 *      interp (the initial bootstrap interp).
 *
 *----------------------------------------------------------------------
 */

Ns_ReturnCode
Ns_TclRegisterTrace(const char *server, Ns_TclTraceProc *proc,
                    const void *arg, Ns_TclTraceType when)
{

    NsServer      *servPtr;
    Ns_ReturnCode  status = NS_OK;

    NS_NONNULL_ASSERT(server != NULL);
    NS_NONNULL_ASSERT(proc != NULL);

    servPtr = NsGetServer(server);
    if (servPtr == NULL) {
        Ns_Log(Error, "Ns_TclRegisterTrace: Invalid server: %s", server);
        status = NS_ERROR;

    } else if (Ns_InfoStarted()) {
        Ns_Log(Error, "Can not register Tcl trace, server already started.");
        status = NS_ERROR;

    } else {
        TclTrace  *tracePtr = ns_malloc(sizeof(TclTrace));

        tracePtr->proc = proc;
        tracePtr->arg = arg;
        tracePtr->when = when;
        tracePtr->nextPtr = NULL;

        /*
         * The trace record becomes owned by the server's Tcl trace list and remains
         * valid for the lifetime of the server.
         */
        tracePtr->prevPtr = servPtr->tcl.lastTracePtr;
        servPtr->tcl.lastTracePtr = tracePtr;
        if (tracePtr->prevPtr != NULL) {
            tracePtr->prevPtr->nextPtr = tracePtr;
        } else {
            servPtr->tcl.firstTracePtr = tracePtr;
        }

        /*
         * Run CREATE and ALLOCATE traces immediately so that commands registered
         * by binary modules can be called by Tcl init scripts sourced by the
         * already initialized interp which loads the modules.
         */

        if ((when == NS_TCL_TRACE_CREATE) || (when == NS_TCL_TRACE_ALLOCATE)) {
            Tcl_Interp *interp = NsTclAllocateInterp(servPtr);

            if ((*proc)(interp, arg) != NS_OK) {
                (void) Ns_TclLogErrorInfo(interp, "\n(context: register trace)");
            }
            Ns_TclDeAllocateInterp(interp);
        }
    }
    return status;
}

#ifdef NS_WITH_DEPRECATED
/*
 *----------------------------------------------------------------------
 *
 * Ns_TclRegisterAtCreate, Ns_TclRegisterAtCleanup,
 * Ns_TclRegisterAtDelete --
 *
 *      Register callbacks for interp create, cleanup, and delete at
 *      startup.  These routines are deprecated in favor of the more
 *      general Ns_TclRegisterTrace. In particular, they do not take a
 *      virtual server argument so must assume the currently
 *      initializing server is the intended server.
 *
 *      Deprecated.
 *
 * Results:
 *      See Ns_TclRegisterTrace.
 *
 * Side effects:
 *      See Ns_TclRegisterTrace.
 *
 *----------------------------------------------------------------------
 */

Ns_ReturnCode
Ns_TclRegisterAtCreate(Ns_TclTraceProc *proc, const void *arg)
{
    return RegisterAt(proc, arg, NS_TCL_TRACE_CREATE);
}

Ns_ReturnCode
Ns_TclRegisterAtCleanup(Ns_TclTraceProc *proc, const void *arg)
{
    return RegisterAt(proc, arg, NS_TCL_TRACE_DEALLOCATE);
}

Ns_ReturnCode
Ns_TclRegisterAtDelete(Ns_TclTraceProc *proc, const void *arg)
{
    return RegisterAt(proc, arg, NS_TCL_TRACE_DELETE);
}

static Ns_ReturnCode
RegisterAt(Ns_TclTraceProc *proc, const void *arg, Ns_TclTraceType when)
{
    const NsServer *servPtr;
    Ns_ReturnCode   status;

    NS_NONNULL_ASSERT(proc != NULL);

    servPtr = NsGetInitServer();
    if (servPtr == NULL) {
        status = NS_ERROR;
    } else {
        status = Ns_TclRegisterTrace(servPtr->server, proc, arg, when);
    }
    return status;
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_TclRegisterDeferred --
 *
 *      Register a procedure to be called when the interp is deallocated.
 *      This is a one-shot FIFO order callback mechanism which is seldom
 *      used.
 *
 *      Deprecated.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Procedure will be called later.
 *
 *----------------------------------------------------------------------
 */

void
Ns_TclRegisterDeferred(Tcl_Interp *interp, Ns_TclDeferProc *proc, void *arg)
{
    NsInterp   *itPtr = NsGetInterpData(interp);

    if (itPtr != NULL) {
        Defer *deferPtr, **nextPtrPtr;

        deferPtr = ns_malloc(sizeof(Defer));
        deferPtr->proc = proc;
        deferPtr->arg = arg;
        deferPtr->nextPtr = NULL;
        nextPtrPtr = &itPtr->firstDeferPtr;
        while (*nextPtrPtr != NULL) {
            nextPtrPtr = &((*nextPtrPtr)->nextPtr);
        }
        *nextPtrPtr = deferPtr;
    }
}
#endif


/*
 *----------------------------------------------------------------------
 *
 * Ns_TclLibrary --
 *
 *      Return the name of the private Tcl lib if configured, or the
 *      global shared library otherwise.
 *
 * Results:
 *      Tcl lib name.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

const char *
Ns_TclLibrary(const char *server)
{
    const NsServer *servPtr = NsGetServer(server);

    return ((servPtr != NULL) ? servPtr->tcl.library : nsconf.tcl.sharedlibrary);
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_TclInterpServer --
 *
 *      Return the name of the server.
 *
 * Results:
 *      Server name, or NULL if not a server interp.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

const char *
Ns_TclInterpServer(Tcl_Interp *interp)
{
    const NsInterp *itPtr;
    const char     *result = NULL;

    NS_NONNULL_ASSERT(interp != NULL);

    itPtr = NsGetInterpData(interp);
    if (itPtr != NULL && itPtr->servPtr != NULL) {
        result = itPtr->servPtr->server;
    }
    return result;
}

const Ns_Server *
Ns_TclInterpServPtr(Tcl_Interp *interp)
{
    const NsInterp  *itPtr;
    const Ns_Server *result = NULL;

    NS_NONNULL_ASSERT(interp != NULL);

    itPtr = NsGetInterpData(interp);
    if (itPtr != NULL) {
        result = (const Ns_Server *)itPtr->servPtr;
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_TclInitModule --
 *
 *      Add a module name to the init list.
 *
 * Results:
 *      NS_ERROR if no such server, NS_OK otherwise.
 *
 * Side effects:
 *      Module will be initialized by the init script later.
 *
 *----------------------------------------------------------------------
 */

Ns_ReturnCode
Ns_TclInitModule(const char *server, const char *module)
{
    NsServer      *servPtr;
    Ns_ReturnCode  status;

    NS_NONNULL_ASSERT(server != NULL);
    NS_NONNULL_ASSERT(module != NULL);

    servPtr = NsGetServer(server);
    if (servPtr == NULL) {
        status = NS_ERROR;
    } else {
        Tcl_DStringAppendElement(&servPtr->tcl.modules, module);
        status = NS_OK;
    }
    return status;
}



/*
 *----------------------------------------------------------------------
 *
 * ICtlAddTrace
 *
 *      Helper function for various trace commands
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      Adding a trace on success.
 *
 *----------------------------------------------------------------------
 */

static int
ICtlAddTrace(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv,  Ns_TclTraceType when)
{
    unsigned int    flags = 0u;
    Tcl_Obj        *scriptObj = NULL;
    TCL_SIZE_T      remain = 0;
    int             result = TCL_OK;
    Ns_ReturnCode   status;

    if (when == NS_TCL_TRACE_NONE) {
        Ns_ObjvSpec     addTraceArgs[] = {
            {"when",       Ns_ObjvIndex,  &flags,     traceWhen},
            {"script",     Ns_ObjvObj,    &scriptObj, NULL},
            {"?arg",       Ns_ObjvArgs,   &remain,    NULL},
            {NULL, NULL, NULL, NULL}
        };
        status = Ns_ParseObjv(NULL, addTraceArgs, interp, 2, objc, objv);
    } else {
        Ns_ObjvSpec     legacyAddTraceArgs[] = {
            {"script",     Ns_ObjvObj,    &scriptObj, NULL},
            {"?arg",       Ns_ObjvArgs,   &remain,    NULL},
            {NULL, NULL, NULL, NULL}
        };
        status = Ns_ParseObjv(NULL, legacyAddTraceArgs, interp, 2, objc, objv);
    }
    if (status != NS_OK) {
        result = TCL_ERROR;
    } else {
        const NsInterp  *itPtr = (const NsInterp *)clientData;
        const NsServer  *servPtr = itPtr->servPtr;

        if (servPtr != NsGetInitServer()) {
            Ns_TclPrintfResult(interp, "cannot add trace %s '%s' after server startup",
                               Tcl_GetString(objv[1]),  Tcl_GetString(scriptObj));
            result = TCL_ERROR;

        } else {
            const Ns_TclCallback *cbPtr;

            /*
             * When NS_TCL_TRACE_NONE was provide, get the value from the
             * parsed flags.
             */
            if (when == NS_TCL_TRACE_NONE) {
                when  = (Ns_TclTraceType)flags;
            }
            cbPtr = Ns_TclNewCallback(interp, (ns_funcptr_t)NsTclTraceProc,
                                      scriptObj, remain, objv + (objc - (TCL_SIZE_T)remain));
            if (Ns_TclRegisterTrace(servPtr->server, NsTclTraceProc, cbPtr, when) != NS_OK) {
                result = TCL_ERROR;
            }
        }
    }
    return result;
}



/*
 *----------------------------------------------------------------------
 *
 * ICtlAddModuleObjCmd - subcommand of NsTclICtlObjCmd --
 *
 *      Implements "ns_ictl addmodule" command.
 *      Add a Tcl module to the list for later initialization.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      Add module.
 *
 *----------------------------------------------------------------------
 */
static int
ICtlAddModuleObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    const NsInterp *itPtr = (const NsInterp *)clientData;
    NsServer       *servPtr = itPtr->servPtr;
    char           *moduleString;
    int             result = TCL_OK;
    Ns_ObjvSpec     args[] = {
        {"module",     Ns_ObjvString,  &moduleString, NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (Ns_ParseObjv(NULL, args, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else if (servPtr != NsGetInitServer()) {
        Ns_TclPrintfResult(interp, "cannot add module '%s' after server startup", moduleString);
        result = TCL_ERROR;

    } else {
        Tcl_DString *dsPtr = &servPtr->tcl.modules;

        Tcl_DStringAppendElement(dsPtr, moduleString);
        Tcl_SetObjResult(interp, Tcl_NewStringObj(dsPtr->string, dsPtr->length));
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * ICtlGetObjCmd - subcommand of NsTclICtlObjCmd --
 *
 *      Implements "ns_ictl get" command.
 *      Get the current init script to evaluate in new interps.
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
ICtlGetObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    const NsInterp *itPtr = (const NsInterp *)clientData;
    NsServer       *servPtr = itPtr->servPtr;
    int             result = TCL_OK;

    if (Ns_ParseObjv(NULL, NULL, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        Ns_RWLockRdLock(&servPtr->tcl.lock);
        Tcl_SetObjResult(interp, Tcl_NewStringObj(servPtr->tcl.script, TCL_INDEX_NONE));
        Ns_RWLockUnlock(&servPtr->tcl.lock);
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * ICtlGetModulesObjCmd - subcommand of NsTclICtlObjCmd --
 *
 *      Implements "ns_ictl getmodules" command.
 *      Return the list of registered modules.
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
ICtlGetModulesObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    const NsInterp *itPtr = (const NsInterp *)clientData;
    NsServer       *servPtr = itPtr->servPtr;
    int             result = TCL_OK;
    Ns_ObjvSpec opts[] = {
        {"-server", Ns_ObjvServer,  &servPtr, NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (Ns_ParseObjv(opts, NULL, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        Tcl_DString *dsPtr = &servPtr->tcl.modules;

        Tcl_SetObjResult(interp, Tcl_NewStringObj(dsPtr->string, dsPtr->length));
    }
    return result;
}



/*
 *----------------------------------------------------------------------
 *
 * ICtlEpochObjCmd - subcommand of NsTclICtlObjCmd --
 *
 *      Implements "ns_ictl epoch" command.
 *      Check the version of this interp against current init script.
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
ICtlEpochObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    const NsInterp *itPtr = (const NsInterp *)clientData;
    NsServer       *servPtr = itPtr->servPtr;
    int             result = TCL_OK;

    if (Ns_ParseObjv(NULL, NULL, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        Ns_RWLockRdLock(&servPtr->tcl.lock);
        Tcl_SetObjResult(interp, Tcl_NewIntObj(servPtr->tcl.epoch));
        Ns_RWLockUnlock(&servPtr->tcl.lock);
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * ICtlMaxconcurrentupdatesObjCmd - subcommand of NsTclICtlObjCmd --
 *
 *      Implements "ns_ictl maxconcurrentupdates" command.  Sets or queries the
 *      number for allowed concurrent updates, when epoch counter is
 *      incremented.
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
ICtlMaxconcurrentupdatesObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int               result = TCL_OK, maxValue = -1;
    Ns_ObjvValueRange posIntRange1 = {1, INT_MAX};
    Ns_ObjvSpec       args[] = {
        {"?max", Ns_ObjvInt, &maxValue, &posIntRange1},
        {NULL, NULL, NULL, NULL}
    };

    if (Ns_ParseObjv(NULL, args, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        Ns_MutexLock(&updateLock);
        if (maxValue != -1) {
            maxConcurrentUpdates = maxValue;
        } else {
            maxValue = maxConcurrentUpdates;
        }
        Ns_MutexUnlock(&updateLock);

        Tcl_SetObjResult(interp, Tcl_NewIntObj(maxValue));
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * ICtlMarkForDeleteObjCmd - subcommand of NsTclICtlObjCmd --
 *
 *      Implements "ns_ictl markfordelete" command.
 *      The interp will be deleted on next deallocation.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      Adding flag to itPtr.
 *
 *----------------------------------------------------------------------
 */

static int
ICtlMarkForDeleteObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    NsInterp  *itPtr = (NsInterp *)clientData;
    int        result = TCL_OK;

    if (Ns_ParseObjv(NULL, NULL, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;
    } else {
        itPtr->deleteInterp = NS_TRUE;
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * ICtlSaveObjCmd - subcommand of NsTclICtlObjCmd --
 *
 *      Implements "ns_ictl save" command.
 *      Save the init script.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      Save bluprint.
 *
 *----------------------------------------------------------------------
 */
static int
ICtlSaveObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int          result = TCL_OK;
    Tcl_Obj     *scriptObj;
    Ns_ObjvSpec  args[] = {
        {"script",     Ns_ObjvObj,  &scriptObj, NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (Ns_ParseObjv(NULL, args, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        const NsInterp *itPtr = (const NsInterp *)clientData;
        NsServer       *servPtr = itPtr->servPtr;
        TCL_SIZE_T      length;
        const char     *script = ns_strdup(Tcl_GetStringFromObj(scriptObj, &length));

        Ns_RWLockWrLock(&servPtr->tcl.lock);
        ns_free_const(servPtr->tcl.script);
        servPtr->tcl.script = script;
        servPtr->tcl.length = length;
        if (++servPtr->tcl.epoch == 0) {
            /*
             * Epoch zero is reserved for new interps.
             */
            ++itPtr->servPtr->tcl.epoch;
        }
        Ns_RWLockUnlock(&servPtr->tcl.lock);
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * ICtlUpdateObjCmd - subcommand of NsTclICtlObjCmd --
 *
 *      Implements "ns_ictl update" command.
 *      Check for and process possible change in the init script.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      Update blueprint.
 *
 *----------------------------------------------------------------------
 */

static int
ICtlUpdateObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    NsInterp    *itPtr = (NsInterp *)clientData;
    int          result;

    if (Ns_ParseObjv(NULL, NULL, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        result = UpdateInterp(itPtr);
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * ICtlCleanupObjCmd - subcommand of NsTclICtlObjCmd --
 *
 *      Implements "ns_ictl cleanup" command.
 *      Invoke the legacy defer callbacks.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      Free memory.
 *
 *----------------------------------------------------------------------
 */

static int
ICtlCleanupObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    NsInterp    *itPtr = (NsInterp *)clientData;
    int          result = TCL_OK;

    if (Ns_ParseObjv(NULL, NULL, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else if (itPtr->firstDeferPtr != NULL) {
        Defer  *deferPtr, *nextPtr;

        for (deferPtr = itPtr->firstDeferPtr; deferPtr != NULL; deferPtr = nextPtr) {
            (*deferPtr->proc)(interp, deferPtr->arg);
            nextPtr = deferPtr->nextPtr;
            ns_free(deferPtr);
        }
        itPtr->firstDeferPtr = NULL;
        result = UpdateInterp(itPtr);
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * ICtlOnCreateObjCmd
 * ICtlOnCleanupObjCmd
 * ICtlOnDeleteObjCmd
 * ICtlTraceObjCmd
 *        - subcommands of NsTclICtlObjCmd --
 *
 *      Implements various trace commands
 *
 *          "ns_ictl oncleanup"
 *          "ns_ictl oncreate
 *          "ns_ictl ondelete"
 *          "ns_ictl oninit"
 *          "ns_ictl trace"
 *
 *      Register script-level interp traces. "ns_ictl trace" is the new
 *      version, the other ones are deprecated 3-argument variants.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      Adding a trace on success.
 *
 *----------------------------------------------------------------------
 */
#ifdef NS_WITH_DEPRECATED
static int
ICtlOnCleanupObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    Ns_LogDeprecated(objv, 2, "ns_ictl trace deallocate ...", NULL);
    return ICtlAddTrace(clientData, interp, objc, objv, NS_TCL_TRACE_DEALLOCATE);
}

static int
ICtlOnCreateObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    Ns_LogDeprecated(objv, 2, "ns_ictl trace create ...", NULL);
    return ICtlAddTrace(clientData, interp, objc, objv, NS_TCL_TRACE_CREATE);
}
static int
ICtlOnDeleteObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    Ns_LogDeprecated(objv, 2, "ns_ictl trace delete ...", NULL);
    return ICtlAddTrace(clientData, interp, objc, objv, NS_TCL_TRACE_DELETE);
}
#endif

static int
ICtlTraceObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    /*
     * Passing NS_TCL_TRACE_NONE as last argument means to get the trace type
     * from the passed-in value
     */
    return ICtlAddTrace(clientData, interp, objc, objv, NS_TCL_TRACE_NONE);
}


/*
 *----------------------------------------------------------------------
 *
 * ICtlGetTracesObjCmd - subcommand of NsTclICtlObjCmd --
 *
 *      Implements "ns_ictl gettraces" command.
 *      Return the script of the specified trace.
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
ICtlGetTracesObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int             result = TCL_OK;
    unsigned int    flags = 0u;
    Ns_ObjvSpec     args[] = {
        {"when", Ns_ObjvIndex,  &flags, traceWhen},
        {NULL, NULL, NULL, NULL}
    };

    if (Ns_ParseObjv(NULL, args, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        const NsInterp  *itPtr = (const NsInterp *)clientData;
        const NsServer  *servPtr = itPtr->servPtr;
        Tcl_DString      ds;
        const TclTrace  *tracePtr;
        Ns_TclTraceType  when = (Ns_TclTraceType)flags;

        Tcl_DStringInit(&ds);
        for (tracePtr = servPtr->tcl.firstTracePtr;
             (tracePtr != NULL);
             tracePtr = tracePtr->nextPtr) {
            if (tracePtr->when == when) {
                Ns_GetProcInfo(&ds, (ns_funcptr_t)tracePtr->proc, tracePtr->arg);
            }
        }
        Tcl_DStringResult(interp, &ds);
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * ICtlRunTracesObjCmd - subcommand of NsTclICtlObjCmd --
 *
 *      Implements "ns_ictl runtraces" command.
 *      Run the specified trace.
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
ICtlRunTracesObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int             result = TCL_OK;
    unsigned int    flags = 0u;
    Ns_ObjvSpec     args[] = {
        {"when", Ns_ObjvIndex,  &flags, traceWhen},
        {NULL, NULL, NULL, NULL}
    };

    if (Ns_ParseObjv(NULL, args, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        NsInterp *itPtr = (NsInterp *)clientData;

        RunTraces(itPtr, (Ns_TclTraceType)flags);
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * NsTclICtlObjCmd --
 *
 *      Implements "ns_ictl". This command is used to control interp state for
 *      virtual server interps.  This command provide internal control
 *      functions required by the init.tcl script and is not intended to be
 *      called by a user directly.  It supports four activities:
 *
 *      1. Managing the list of "modules" to initialize.
 *      2. Saving the init script for evaluation with new interps.
 *      3. Checking for change of the init script.
 *      4. Register script-level traces.
 *
 *      See init.tcl for details.
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      Depends on the subcommand.
 *
 *----------------------------------------------------------------------
 */

int
NsTclICtlObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    const Ns_SubCmdSpec subcmds[] = {
        {"addmodule",            ICtlAddModuleObjCmd},
        {"cleanup",              ICtlCleanupObjCmd},
        {"epoch",                ICtlEpochObjCmd},
        {"get",                  ICtlGetObjCmd},
        {"getmodules",           ICtlGetModulesObjCmd},
        {"gettraces",            ICtlGetTracesObjCmd},
        {"markfordelete",        ICtlMarkForDeleteObjCmd},
        {"maxconcurrentupdates", ICtlMaxconcurrentupdatesObjCmd},
        {"moduleinfo",           NsTclModuleInfoObjCmd},
#ifdef NS_WITH_DEPRECATED
        {"oncleanup",            ICtlOnCleanupObjCmd},
        {"oncreate",             ICtlOnCreateObjCmd},
        {"ondelete",             ICtlOnDeleteObjCmd},
        {"oninit",               ICtlOnCreateObjCmd},
#endif
        {"runtraces",            ICtlRunTracesObjCmd},
        {"save",                 ICtlSaveObjCmd},
        {"trace",                ICtlTraceObjCmd},
        {"update",               ICtlUpdateObjCmd},
        {NULL, NULL}
    };

    return Ns_SubcmdObjv(subcmds, clientData, interp, objc, objv);
}


/*
 *----------------------------------------------------------------------
 *
 * NsTclAtCloseObjCmd --
 *
 *      Implements "ns_atclose".
 *
 * Results:
 *      Tcl result.
 *
 * Side effects:
 *      Script will be invoked when the connection is closed.  Note
 *      the connection may continue execution, e.g., with continued
 *      ADP code, traces, etc.
 *
 *----------------------------------------------------------------------
 */

int
NsTclAtCloseObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    NsInterp  *itPtr = (NsInterp *)clientData;
    AtClose   *atPtr;
    int        result = TCL_OK;

    if (objc < 2) {
        Tcl_WrongNumArgs(interp, 1, objv, "/script/ ?/arg .../?");
        result = TCL_ERROR;

    } else if (NsConnRequire(interp, NS_CONN_REQUIRE_ALL, NULL, &result) != NS_OK) {
        /*
         * Might be a soft error.
         */

    } else {
        atPtr = ns_malloc(sizeof(AtClose));
        atPtr->nextPtr = itPtr->firstAtClosePtr;
        itPtr->firstAtClosePtr = atPtr;
        atPtr->objPtr = Tcl_ConcatObj((TCL_SIZE_T)(objc-1), objv+1);
        Tcl_IncrRefCount(atPtr->objPtr);
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * NsTclRunAtClose --
 *
 *      Run and then free any registered connection at-close scripts.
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
NsTclRunAtClose(NsInterp *itPtr)
{
    Tcl_Interp  *interp;
    AtClose     *atPtr, *nextPtr;

    NS_NONNULL_ASSERT(itPtr != NULL);

    interp = itPtr->interp;

    for (atPtr = itPtr->firstAtClosePtr; atPtr != NULL; atPtr = nextPtr) {
        assert(atPtr->objPtr != NULL);
        if (Tcl_EvalObjEx(interp, atPtr->objPtr, TCL_EVAL_DIRECT) != TCL_OK) {
            (void) Ns_TclLogErrorInfo(interp, "\n(context: at close)");
        }
        Tcl_DecrRefCount(atPtr->objPtr);
        nextPtr = atPtr->nextPtr;
        ns_free(atPtr);
    }
    itPtr->firstAtClosePtr = NULL;
}


/*
 *----------------------------------------------------------------------
 *
 * NsTclInitServer --
 *
 *      Evaluate server initialization script at startup.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Depends on init script (normally init.tcl).
 *
 *----------------------------------------------------------------------
 */

void
NsTclInitServer(const char *server)
{
    NsServer *servPtr;

    NS_NONNULL_ASSERT(server != NULL);

    servPtr = NsGetServer(server);
    if (servPtr != NULL) {
        Tcl_Interp *interp = NsTclAllocateInterp(servPtr);

        if ( Tcl_FSEvalFile(interp, servPtr->tcl.initfile) != TCL_OK) {
            Tcl_DString ds;

            Tcl_DStringInit(&ds);
            (void) Ns_TclLogErrorInfo(interp,
                                      Ns_DStringPrintf(&ds, "\n(context: init server %s)", server));
            Tcl_DStringFree(&ds);
            Ns_Fatal("tclinit: invalid init file: %s", Tcl_GetString(servPtr->tcl.initfile));
        }
        Ns_TclDeAllocateInterp(interp);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * NsTclAppInit --
 *
 *      Initialize an interactive command interp with basic and
 *      server commands using the default virtual server.
 *
 * Results:
 *      Tcl result.
 *
 * Side effects:
 *      Override Tcl exit command so that proper server shutdown
 *      takes place.
 *
 *----------------------------------------------------------------------
 */

int
NsTclAppInit(Tcl_Interp *interp)
{
    NsServer *servPtr;
    int       result = TCL_OK;

    servPtr = NsGetServer(nsconf.defaultServer);
    if (servPtr == NULL) {
        Ns_Log(Bug, "NsTclAppInit: invalid default server: %s",
               nsconf.defaultServer);
        result = TCL_ERROR;

    } else if (Tcl_Init(interp) != TCL_OK) {
        result = TCL_ERROR;

    } else {
        (void) Tcl_SetVar(interp, "tcl_rcFileName", "~/.nsdrc", TCL_GLOBAL_ONLY);
        (void) PopInterp(servPtr, interp);
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * NsGetInterpData --
 *
 *      Return the interp's NsInterp structure from assoc data.
 *      This routine is used when the NsInterp is needed and
 *      not available as command ClientData.
 *
 * Results:
 *      Pointer to NsInterp or NULL if none.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

NsInterp *
NsGetInterpData(Tcl_Interp *interp)
{
    NS_NONNULL_ASSERT(interp != NULL);
    return Tcl_GetAssocData(interp, "ns:data", NULL);
}


/*
 *----------------------------------------------------------------------
 *
 * NsFreeConnInterp --
 *
 *      Free the interp data, if any, for given connection.  This
 *      routine is called at the end of connection processing.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      See PushInterp.
 *
 *----------------------------------------------------------------------
 */

void
NsFreeConnInterp(Conn *connPtr)
{
    NsInterp *itPtr = connPtr->itPtr;

    if (itPtr != NULL) {
        RunTraces(itPtr, NS_TCL_TRACE_FREECONN);
        itPtr->conn = NULL;
        itPtr->nsconn.flags = 0u;
        PushInterp(itPtr);
        connPtr->itPtr = NULL;
    }
}


/*
 *----------------------------------------------------------------------
 *
 * NsTclTraceProc --
 *
 *      Eval a registered Tcl interp trace callback.
 *
 * Results:
 *      Tcl result code from script eval.
 *
 * Side effects:
 *      Depends on script.
 *
 *----------------------------------------------------------------------
 */

int
NsTclTraceProc(Tcl_Interp *interp, const void *arg)
{
    const Ns_TclCallback *cbPtr = arg;
    int                   result;

    result = Ns_TclEvalCallback(interp, cbPtr, NULL, NS_SENTINEL);
    if (unlikely(result != TCL_OK)) {
        (void) Ns_TclLogErrorInfo(interp, "\n(context: trace proc)");
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * PopInterp --
 *
 *      Get virtual-server interp from the per-thread cache and
 *      increment the reference count.  Allocate a new interp if
 *      necessary.
 *
 * Results:
 *      NsInterp.
 *
 * Side effects:
 *      Will invoke alloc traces if not recursively allocated and, if
 *      the interp is new, create traces.
 *
 *----------------------------------------------------------------------
 */

static NsInterp *
PopInterp(const NsServer *servPtr, Tcl_Interp *interp)
{
    NsInterp      *itPtr;
    Tcl_HashEntry *hPtr;

    /*
     * Get an already initialized interp for the given virtual server
     * on this thread.  If it doesn't yet exist, create and
     * initialize one.
     */
    hPtr = GetCacheEntry(servPtr);
    itPtr = Tcl_GetHashValue(hPtr);
    if (itPtr == NULL) {
        if (nsconf.tcl.lockoninit) {
            Ns_CsEnter(&popInterpCsLock);
        }
        if (interp != NULL) {
            itPtr = NewInterpData(interp, servPtr);
        } else {
            interp = CreateInterp(&itPtr, servPtr);
        }
        if (servPtr != NULL) {
            itPtr->servPtr = ns_const2voidp(servPtr);
            NsTclAddServerCmds(itPtr);
            RunTraces(itPtr, NS_TCL_TRACE_CREATE);
            if (UpdateInterp(itPtr) != TCL_OK) {
                (void) Ns_TclLogErrorInfo(interp, "\n(context: update interpreter)");
            }
        } else {
            RunTraces(itPtr, NS_TCL_TRACE_CREATE);
        }
        if (nsconf.tcl.lockoninit) {
            Ns_CsLeave(&popInterpCsLock);
        }
        Tcl_SetHashValue(hPtr, itPtr);
    }


    /*
     * Run allocation traces once.
     */

    if (++itPtr->refcnt == 1) {
        RunTraces(itPtr, NS_TCL_TRACE_ALLOCATE);
    }

    return itPtr;
}


/*
 *----------------------------------------------------------------------
 *
 * PushInterp --
 *
 *      Return a virtual-server interp to the thread cache.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      May invoke de-alloc traces, destroy interp if no longer
 *      being used.
 *
 *----------------------------------------------------------------------
 */

static void
PushInterp(NsInterp *itPtr)
{
    Tcl_Interp *interp;
    bool        ok = NS_TRUE;

    NS_NONNULL_ASSERT(itPtr != NULL);

    interp = itPtr->interp;

    /*
     * Evaluate the deallocation traces once to perform various garbage
     * collection and then either delete the interp or push it back on the
     * per-thread list.
     */
    if (itPtr->refcnt == 1) {
        RunTraces(itPtr, NS_TCL_TRACE_DEALLOCATE);
        if (itPtr->deleteInterp) {
            Ns_Log(Debug, "ns_markfordelete: true");
            Ns_TclDestroyInterp(interp);
            ok = NS_FALSE;
        }
    }
    if (ok) {
        Tcl_ResetResult(interp);
        itPtr->refcnt--;

        assert(itPtr->refcnt >= 0);
    }
}


/*
 *----------------------------------------------------------------------
 *
 * GetCacheEntry --
 *
 *      Get hash entry in per-thread interp cache for given virtual
 *      server.
 *
 * Results:
 *      Pointer to hash entry.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

static Tcl_HashEntry *
GetCacheEntry(const NsServer *servPtr)
{
    Tcl_HashTable *tablePtr;
    int ignored;

    tablePtr = Ns_TlsGet(&tls);
    if (tablePtr == NULL) {
        tablePtr = ns_malloc(sizeof(Tcl_HashTable));
        Tcl_InitHashTable(tablePtr, TCL_ONE_WORD_KEYS);
        Ns_TlsSet(&tls, tablePtr);
    }
    return Tcl_CreateHashEntry(tablePtr, (const char *) servPtr, &ignored);
}


/*
 *----------------------------------------------------------------------
 *
 * NsTclCreateInterp --
 *
 *      Create a fresh new Tcl interp. The creation is serialized to
 *      prevent concurrent interp creations.
 *
 * Results:
 *      Tcl_Interp pointer.
 *
 * Side effects:
 *      Depends on Tcl library init scripts, errors will be logged.
 *
 *----------------------------------------------------------------------
 */

Tcl_Interp *
NsTclCreateInterp(void) {
    Tcl_Interp *interp;

    if (concurrent_interp_create) {
        interp = Tcl_CreateInterp();
    } else {
        Ns_MutexLock(&interpLock);
        interp = Tcl_CreateInterp();
        Ns_MutexUnlock(&interpLock);
    }
    return interp;
}


/*
 *----------------------------------------------------------------------
 *
 * CreateInterp --
 *
 *      Create a fresh new Tcl interp configured for NaviServer
 *
 * Results:
 *      Tcl_Interp pointer.
 *
 * Side effects:
 *      Depends on Tcl library init scripts, errors will be logged.
 *
 *----------------------------------------------------------------------
 */
static Tcl_Interp *
CreateInterp(NsInterp **itPtrPtr, const NsServer *servPtr)
{
    NsInterp   *itPtr;
    Tcl_Interp *interp;

    NS_NONNULL_ASSERT(itPtrPtr != NULL);

    /*
     * Create and initialize a basic Tcl interp.
     */

    interp = NsTclCreateInterp();

    Tcl_InitMemory(interp);
    if (Tcl_Init(interp) != TCL_OK) {
        (void) Ns_TclLogErrorInfo(interp, "\n(context: create interpreter)");
    }

    /*
     * Make sure, the system encoding is UTF-8. Changing the system
     * encoding at run time is a potentially dangerous operation, since
     * Tcl might be loading already files based on a previous
     * encoding in another thread. So, we want to perform this
     * operation only once for all threads.
     */
    if (strcmp("utf-8", Tcl_GetEncodingName(Tcl_GetEncoding(interp, NULL))) != 0) {
        int result = Tcl_SetSystemEncoding(interp, "utf-8");

        if (result != TCL_OK) {
            (void) Ns_TclLogErrorInfo(interp, "\n(context: set system encoding to utf-8)");
        }
    }

    /*
     * Allocate and associate a new NsInterp struct for the interp.
     */

    itPtr = NewInterpData(interp, servPtr);
    itPtr->currentTrace = 0u;
    *itPtrPtr = itPtr;

    return interp;
}

/*
 *----------------------------------------------------------------------
 *
 * InitializeInterpData --
 *
 *      Initialize once the data structures needed for Tcl interpreters.
 *
 * Results:
 *      Boolean value, has to return NS_TRUE for Windows compatibility.
 *
 * Side effects:
 *      One-time initializations.
 *
 *----------------------------------------------------------------------
 */
static bool InitializeInterpData(void) {
    Tcl_Obj *tmpObj = Tcl_NewIntObj(0);

    NS_intTypePtr = tmpObj->typePtr;
    /*fprintf(stderr, "==== InitializeInterpData %p\n", (void*)NS_intTypePtr);*/
    Tcl_DecrRefCount(tmpObj);

#if defined(_WIN32) || defined(HAVE_PTHREAD)
     Ns_MasterLock();
#endif

    NsTclInitQueueType();
    NsTclInitAddrType();
    NsTclInitTimeType();
    NsTclInitMemUnitType();
#ifdef NS_WITH_DEPRECATED
    NsTclInitKeylistType();
#endif

#if defined(_WIN32) || defined(HAVE_PTHREAD)
     Ns_MasterUnlock();
#endif

     return NS_TRUE;
}


/*
 *----------------------------------------------------------------------
 *
 * NewInterpData --
 *
 *      Create a new NsInterp struct for the given interp, adding
 *      basic commands and associating it with the interp.
 *
 * Results:
 *      Pointer to new NsInterp struct.
 *
 * Side effects:
 *      Depends on Tcl init script sourced by Tcl_Init.  Some Tcl
 *      object types will be initialized on first call.
 *
 *----------------------------------------------------------------------
 */

static NsInterp *
NewInterpData(Tcl_Interp *interp, const NsServer *servPtr)
{
    NsInterp *itPtr;

    NS_NONNULL_ASSERT(interp != NULL);

    /*
     * Core one-time server initialization to add a few Tcl_Obj
     * types.  These calls cannot be in NsTclInit above because
     * Tcl is not fully initialized at libnsd load time.
     */
    NS_INIT_ONCE(InitializeInterpData);
    /*
     * Allocate and initialize a new NsInterp struct.
     */

    itPtr = NsGetInterpData(interp);
    if (itPtr == NULL) {
        itPtr = ns_calloc(1u, sizeof(NsInterp));
        itPtr->interp = interp;
        itPtr->servPtr = ns_const2voidp(servPtr);
        Tcl_InitHashTable(&itPtr->sets, TCL_STRING_KEYS);
        Tcl_InitHashTable(&itPtr->chans, TCL_STRING_KEYS);
        Tcl_InitHashTable(&itPtr->httpRequests, TCL_STRING_KEYS);
        NsAdpInit(itPtr);

        /*
         * Associate the new NsInterp with this interp.  At interp delete
         * time, Tcl will call FreeInterpData to cleanup the struct.
         */

        Tcl_SetAssocData(interp, "ns:data", FreeInterpData, itPtr);

        /*
         * Add basic commands which function without a virtual server.
         */

        NsTclAddBasicCmds(itPtr);
    }

    return itPtr;
}


/*
 *----------------------------------------------------------------------
 *
 * UpdateInterp --
 *
 *      Update the state of an interp by evaluating the saved script
 *      whenever the epoch changes.
 *
 * Results:
 *      Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

static int
UpdateInterp(NsInterp *itPtr)
{
    NsServer   *servPtr;
    int         result = TCL_OK, epoch;
    int         activeUpdates = 0, updateLimit = 0;
    TCL_SIZE_T  scriptLength = 0;
    const char *script = NULL;
    bool        doUpdateNow = NS_FALSE;

    NS_NONNULL_ASSERT(itPtr != NULL);
    servPtr = itPtr->servPtr;

    /*
     * A reader-writer lock is used on the assumption updates are rare and
     * likely expensive to evaluate if the virtual server contains significant
     * state. The Rd lock is here, since we are just reading the protected
     * variables.
     *
     * In the code block below, we want to avoid running the blueprint update
     * under the lock. Therefore, we copy the blueprint script with ns_strdup.
     */
    Ns_RWLockRdLock(&servPtr->tcl.lock);
    if (itPtr->epoch != servPtr->tcl.epoch) {
        epoch = servPtr->tcl.epoch;
        /*
         * Reserve an update slot under the process-wide lock. A fresh
         * interpreter must initialize even when all slots are occupied.
         */
        Ns_MutexLock(&updateLock);
        updateLimit = maxConcurrentUpdates;
        doUpdateNow = (itPtr->epoch < 1) || (concurrentUpdates < updateLimit);
        if (doUpdateNow) {
            concurrentUpdates++;
        }
        activeUpdates = concurrentUpdates;
        Ns_MutexUnlock(&updateLock);

        if (doUpdateNow) {
            script = ns_strdup(servPtr->tcl.script);
            scriptLength = servPtr->tcl.length;
        }
    } else {
        epoch = itPtr->epoch;
    }
    Ns_RWLockUnlock(&servPtr->tcl.lock);

    if (itPtr->epoch != epoch) {
        if (doUpdateNow) {
            Ns_Time startTime, now, diffTime;

            Ns_Log(Notice, "start update interpreter %s to epoch %d, concurrent %d",
                   servPtr->server, epoch, activeUpdates);
            Ns_GetTime(&startTime);
            result = Tcl_EvalEx(itPtr->interp, script,
                                scriptLength, TCL_EVAL_GLOBAL);
            Ns_GetTime(&now);
            Ns_DiffTime(&now, &startTime, &diffTime);
            itPtr->epoch = epoch;
            ns_free_const(script);

            Ns_MutexLock(&updateLock);
            activeUpdates = concurrentUpdates--;
            Ns_MutexUnlock(&updateLock);

            Ns_Log(Notice, "update interpreter %s to epoch %d done, trace %s, time "
                   NS_TIME_FMT " secs concurrent %d",
                   servPtr->server, epoch,
                   GetTraceLabel(itPtr->currentTrace),
                   (int64_t) diffTime.sec, diffTime.usec,
                   activeUpdates);
        } else {
            Ns_Log(Notice, "postponed update, %s epoch %d interpreter (concurrent %d max %d)",
                   servPtr->server, epoch, activeUpdates, updateLimit);
        }
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * RunTraces, LogTrace --
 *
 *      Execute interp trace callbacks.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Depends on callbacks. Event may be logged.
 *
 *----------------------------------------------------------------------
 */
static void
RunTraces(NsInterp *itPtr, Ns_TclTraceType why)
{
    const TclTrace *tracePtr;
    const NsServer *servPtr;

    NS_NONNULL_ASSERT(itPtr != NULL);

    servPtr = itPtr->servPtr;
    if (servPtr != NULL) {

        //Ns_Log(Notice, "RunTraces %d", (int)why);
        itPtr->currentTrace = why;

        switch (why) {
        case NS_TCL_TRACE_FREECONN:   NS_FALL_THROUGH; /* fall through */
        case NS_TCL_TRACE_DEALLOCATE: NS_FALL_THROUGH; /* fall through */
        case NS_TCL_TRACE_DELETE:
            /*
             * Run finalization traces in LIFO order.
             */
            tracePtr = servPtr->tcl.lastTracePtr;
            while (tracePtr != NULL) {
                if (tracePtr->when == why) {
                    LogTrace(itPtr, tracePtr, why);
                    if ((*tracePtr->proc)(itPtr->interp, tracePtr->arg) != TCL_OK) {
                        LogErrorInTrace(itPtr, "trace", why);
                    }
                }
                tracePtr = tracePtr->prevPtr;
            }
            break;

        case NS_TCL_TRACE_ALLOCATE:  NS_FALL_THROUGH; /* fall through */
        case NS_TCL_TRACE_CREATE:    NS_FALL_THROUGH; /* fall through */
        case NS_TCL_TRACE_GETCONN:   NS_FALL_THROUGH; /* fall through */
        case NS_TCL_TRACE_IDLE:
            /*
             * Run initialization traces in FIFO order.
             */
            tracePtr = servPtr->tcl.firstTracePtr;
            while (tracePtr != NULL) {
                if (tracePtr->when == why) {
                    LogTrace(itPtr, tracePtr, why);
                    if ((*tracePtr->proc)(itPtr->interp, tracePtr->arg) != TCL_OK) {
                        LogErrorInTrace(itPtr, "trace", why);
                    }
                }
                tracePtr = tracePtr->nextPtr;
            }
            break;

        case NS_TCL_TRACE_NONE:
            break;
        }
    }
    itPtr->currentTrace = 0u;
}

static void
LogTrace(const NsInterp *itPtr, const TclTrace *tracePtr, Ns_TclTraceType why)
{
    NS_NONNULL_ASSERT(itPtr != NULL);
    NS_NONNULL_ASSERT(tracePtr != NULL);

    if (Ns_LogSeverityEnabled(Debug)) {
        Tcl_DString ds;

        Tcl_DStringInit(&ds);
        Tcl_DStringAppend(&ds, GetTraceLabel(why), TCL_INDEX_NONE);
        Tcl_DStringAppend(&ds, " ", 1);
        Ns_GetProcInfo(&ds, (ns_funcptr_t)tracePtr->proc, tracePtr->arg);
        Ns_Log(Debug, "ns:interptrace[%s]: %s", itPtr->servPtr->server, ds.string);
        Tcl_DStringFree(&ds);
    }
}

static void
LogErrorInTrace(const NsInterp *itPtr, const char *context, Ns_TclTraceType why) {
    Tcl_DString ds;

    NS_NONNULL_ASSERT(itPtr != NULL);

    Tcl_DStringInit(&ds);
    Ns_DStringPrintf(&ds, "\n(context: %s %s)", context, GetTraceLabel(why));
    (void) Ns_TclLogErrorInfo(itPtr->interp, ds.string);
    Tcl_DStringFree(&ds);
}


/*
 *----------------------------------------------------------------------
 *
 * FreeInterpData --
 *
 *      Tcl assoc data callback to destroy the per-interp NsInterp
 *      structure at interp delete time.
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
FreeInterpData(ClientData clientData, Tcl_Interp *UNUSED(interp))
{
    NsInterp *itPtr = (NsInterp *)clientData;

    NsAdpFree(itPtr);
    Tcl_DeleteHashTable(&itPtr->sets);
    NsTclFreeChannels(itPtr);
    Tcl_DeleteHashTable(&itPtr->chans);
    Tcl_DeleteHashTable(&itPtr->httpRequests);

    ns_free(itPtr);
}


/*
 *----------------------------------------------------------------------
 *
 * DeleteInterps --
 *
 *      Tls callback to delete all cache virtual-server interps at
 *      thread exit time.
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
DeleteInterps(void *arg)
{
    Tcl_HashTable       *tablePtr = arg;
    const Tcl_HashEntry *hPtr;
    Tcl_HashSearch       search;

    hPtr = Tcl_FirstHashEntry(tablePtr, &search);
    while (hPtr != NULL) {
        const NsInterp *itPtr;

        itPtr = Tcl_GetHashValue(hPtr);
        if ((itPtr != NULL) && (itPtr->interp != NULL)) {
            Ns_TclDestroyInterp(itPtr->interp);
        }
        hPtr = Tcl_NextHashEntry(&search);
    }
    Tcl_DeleteHashTable(tablePtr);
    ns_free(tablePtr);
}
/*
 *----------------------------------------------------------------------
 *
 * NsForeachHashValue --
 *
 *      Iterate over every entry in a Tcl_HashTable and invoke a user-supplied
 *      function on each entry's value.
 *
 * Parameters:
 *      tablePtr   - pointer to the Tcl_HashTable to traverse.
 *      fn         - callback of type NsHashValueProc, called as fn(value, ctx).
 *      ctx        - user-provided context passed through to fn.
 *
 * Results:
 *      Returns NS_OK if all invocations of fn returned NS_OK. If fn returns
 *      any other Ns_ReturnCode, iteration stops immediately and that code
 *      is returned.
 *
 * Side Effects:
 *      Arbitrary, depending on what fn does.
 *
 *----------------------------------------------------------------------
 */
Ns_ReturnCode NsForeachHashValue(Tcl_HashTable *tablePtr, NsHashValueProc fn, const void *ctx)
{
    Ns_ReturnCode result = NS_OK;
    const Tcl_HashEntry *hPtr;
    Tcl_HashSearch       search;

    hPtr = Tcl_FirstHashEntry(tablePtr, &search);
    while (hPtr != NULL) {
        result = fn(Tcl_GetHashValue(hPtr), ctx);
        if (result != NS_OK) {
            break;
        }
        hPtr = Tcl_NextHashEntry(&search);
    }

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * NsForeachHashKeyValue --
 *
 *      Iterate over every entry in a Tcl_HashTable and invoke a user-supplied
 *      function on each entry's key and value.
 *
 * Parameters:
 *      tablePtr   - pointer to the Tcl_HashTable to traverse.
 *      fn         - callback of type NsHashKeyValueProc, called as
 *                   fn(key, value, ctx).
 *      ctx        - user-provided context passed through to fn.
 *
 * Results:
 *      Returns NS_OK if all invocations of fn returned NS_OK. If fn returns
 *      any other Ns_ReturnCode, iteration stops immediately and that code
 *      is returned.
 *
 * Side Effects:
 *      Arbitrary, depending on what fn does.
 *
 *----------------------------------------------------------------------
 */
Ns_ReturnCode NsForeachHashKeyValue(Tcl_HashTable *tablePtr, NsHashKeyValueProc fn, const void *ctx)
{
    Ns_ReturnCode result = NS_OK;
    const Tcl_HashEntry *hPtr;
    Tcl_HashSearch       search;

    hPtr = Tcl_FirstHashEntry(tablePtr, &search);
    while (hPtr != NULL) {
        result = fn(Ns_TclGetHashKeyValue(tablePtr, hPtr), Tcl_GetHashValue(hPtr), ctx);
        if (result != NS_OK) {
            break;
        }
        hPtr = Tcl_NextHashEntry(&search);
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
