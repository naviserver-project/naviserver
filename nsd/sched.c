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
 * sched.c --
 *
 *  Support for the background task and scheduled procedure interfaces.  The
 *  implementation of the priority queue based on a binary heap. A binary heap
 *  has the following characteristics:
 *
 *   - Cost of insertion:                O(log N)
 *   - Cost of deletion:                 O(log N)
 *   - Cost of change of key value:      O(log N) (not used here)
 *   - Cost of smallest (largest) value: O(1)
 *
 *  The binary heap code is based on:
 *
 *      "Chapter 9. Priority Queues and Heapsort", Sedgewick "Algorithms
 *       in C, 3rd Edition", Addison-Wesley, 1998.
 *
 *       https://algs4.cs.princeton.edu/24pq/
 */

#include "nsd.h"

/*
 * The following two defines can be used to turn on consistency checking and
 * intense tracing of the scheduling/unscheduling of the commands.
 *
 * #define NS_SCHED_CONSISTENCY_CHECK
 * #define NS_SCHED_TRACE_EVENTS
 */

/*
 * The following structure defines a scheduled event.
 */

typedef struct Event {
    struct Event   *nextPtr;
    Tcl_HashEntry  *hPtr;       /* Entry in event hash or NULL if deleted. */
    int             id;         /* Unique event id. */
    int             qid;        /* Current priority queue id. */
    Ns_Time         nextqueue;  /* Next time to queue for run. */
    Ns_Time         lastqueue;  /* Last time queued for run. */
    Ns_Time         laststart;  /* Last time run started. */
    Ns_Time         lastend;    /* Last time run finished. */
    Ns_Time         interval;   /* Interval specification. */
    Ns_Time         scheduled;  /* The scheduled time. */
    Ns_SchedProc   *proc;       /* Procedure to execute. */
    void           *arg;        /* Client data for procedure. */
    Ns_SchedProc   *deleteProc; /* Procedure to cleanup when done (if any). */
    unsigned int    flags;      /* One or more of NS_SCHED_ONCE, NS_SCHED_THREAD,
                                 * NS_SCHED_DAILY, or NS_SCHED_WEEKLY. */
    bool            waslate;    /* true while we are in a \"late\" period */
} Event;

/*
 * Local functions defined in this file.
 */

static Ns_ThreadProc SchedThread;       /* Detached event firing thread. */
static void StartWorkers(void);        /* Called with scheduler lock held. */
static Ns_ThreadProc EventThread;       /* Proc for NS_SCHED_THREAD events. */
static Event *DeQueueEvent(int k);      /* Remove event from heap. */
static void FreeEvent(Event *ePtr)      /* Free completed or cancelled event. */
    NS_GNUC_NONNULL(1);
static void QueueEvent(Event *ePtr)     /* Queue event on heap. */
    NS_GNUC_NONNULL(1);
static void Exchange(int i, int j);     /* Exchange elements in the global queue */
static bool Larger(int j, int k);       /* Function defining the sorting
                                           criterium of the binary heap */


/*
 * Static variables defined in this file.
 */

static Tcl_HashTable eventsTable;   /* Hash table of events. */
static Ns_Mutex lock = NULL;        /* Lock around heap and hash table. */
static Ns_Cond schedcond = NULL;    /* Condition to wakeup SchedThread. */
static Ns_Cond eventcond = NULL;    /* Condition to wakeup EventThread(s). */
static Event **queue = NULL;        /* Heap priority queue (dynamically re-sized). */
static Event *firstEventPtr = NULL; /* Pointer to the first event */
static int nqueue = 0;              /* Number of events in queue. */
static int maxqueue = 0;            /* Max queue events (dynamically re-sized). */

static int nThreads = 0;            /* Total number of running threads */
static int nIdleThreads = 0;        /* Number of idle/reserved worker threads */
static int nRetainedThreads = 0;
static uintptr_t nextWorkerId = 0;
typedef struct {
    uintptr_t id;
    bool retained;
} Worker;
static int nWorkerQueue = 0;        /* Dispatched events awaiting a worker. */
static int peakWorkerQueue = 0, peakWorkers = 0;

static bool running = NS_FALSE;
static bool shutdownPending = NS_FALSE;
static Ns_Thread schedThread;

/* Fixed-size process-lifetime diagnostics, protected by lock. No per-tick logs. */
typedef struct {
    Tcl_WideInt count, slowCount;
    double lastSeconds, totalSeconds, maxSeconds;
    int lastId, maxId;
    Ns_Time maxObservedAt;           /* Counter update time, Unix epoch. */
    char maxCallback[1025];          /* Bounded copy; never an event pointer. */
    bool maxCallbackTruncated;
} SchedTiming;
static SchedTiming wakeReturnTiming, lockTiming, callbackTiming, dispatchTiming;
static SchedTiming dispatchDelayTiming, workerQueueTiming, threadedCallbackTiming, overrunTiming;
static Ns_Time nextLateLog = {0, 0}, nextCallbackLog = {0, 0};
static Tcl_WideInt lateLogsSuppressed = 0, callbackLogsSuppressed = 0;

static void RecordSchedTiming(SchedTiming *timing, double seconds, int id, const Event *event)
    NS_GNUC_NONNULL(1);

static double
SchedSeconds(const Ns_Time *start, const Ns_Time *end)
{
    Ns_Time delta;

    if (Ns_DiffTime(end, start, &delta) <= 0) {
        return 0.0;
    }
    return (double)delta.sec + (double)delta.usec / 1000000.0;
}

/*
 *----------------------------------------------------------------------
 *
 * RecordSchedTiming --
 *
 *      Update a timing accumulator while holding the scheduler mutex. Only
 *      a new positive maximum formats/copies callback information, before
 *      the event or its client data can be freed. NULL event falls back to
 *      the live ID table; cancelled wait targets may have no description.
 *
 * Results:
 *      None.
 *
 * Side Effects:
 *      Updates fixed-size counters and maximum context. Callback text is
 *      limited to 1024 bytes, truncated at a UTF-8 character boundary.
 *
 *----------------------------------------------------------------------
 */

static void
RecordSchedTiming(SchedTiming *timing, double seconds, int id, const Event *event)
{
    ++timing->count;
    timing->lastSeconds = seconds;
    timing->lastId = id;
    timing->totalSeconds += seconds;
    if (seconds > 0.1) {
        ++timing->slowCount;
    }
    if (seconds > timing->maxSeconds) {
        Tcl_DString description;
        size_t length;

        timing->maxSeconds = seconds;
        timing->maxId = id;
        Ns_GetTime(&timing->maxObservedAt);
        timing->maxCallback[0] = '\0';
        timing->maxCallbackTruncated = NS_FALSE;
        if (event == NULL && id >= 0) {
            const Tcl_HashEntry *hPtr = Tcl_FindHashEntry(&eventsTable, INT2PTR(id));

            if (hPtr != NULL) {
                event = Tcl_GetHashValue(hPtr);
            }
        }
        if (event != NULL) {
            Tcl_DStringInit(&description);
            Ns_GetProcInfo(&description, (ns_funcptr_t)event->proc, event->arg);
            length = (size_t)Tcl_DStringLength(&description);
            if (length > sizeof(timing->maxCallback) - 1u) {
                length = sizeof(timing->maxCallback) - 1u;
                timing->maxCallbackTruncated = NS_TRUE;
                while (length > 0u && (((unsigned char)description.string[length] & 0xc0u) == 0x80u)) {
                    --length;
                }
            }
            memcpy(timing->maxCallback, description.string, length);
            timing->maxCallback[length] = '\0';
            Tcl_DStringFree(&description);
        }
    }
}

/* Only the dispatch thread uses this wrapper; counters exclude condition waits. */
static void
SchedLock(void)
{
    Ns_Time start, end;

    Ns_GetTime(&start);
    Ns_MutexLock(&lock);
    Ns_GetTime(&end);
    RecordSchedTiming(&lockTiming, SchedSeconds(&start, &end), -1, NULL);
}

void
NsGetSchedulerStats(Tcl_Interp *interp)
{
    Tcl_Obj *result = Tcl_NewDictObj();
    const char *names[] = {"waitReturnLateness", "mutexAcquisition", "nonThreadedCallbacks", "dispatchLateness",
                           "dispatchDelay", "workerQueueDelay", "threadedCallbacks", "callbackOverrun"};
    const SchedTiming *timings[] = {&wakeReturnTiming, &lockTiming, &callbackTiming, &dispatchTiming,
                                    &dispatchDelayTiming, &workerQueueTiming, &threadedCallbackTiming, &overrunTiming};
    size_t i;

    Ns_MutexLock(&lock);
    for (i = 0; i < sizeof(timings)/sizeof(timings[0]); ++i) {
        const SchedTiming *t = timings[i];
        Tcl_Obj *entry = Tcl_NewDictObj();

#define SCHED_FIELD(key, value) Tcl_DictObjPut(NULL, entry, Tcl_NewStringObj(key, TCL_INDEX_NONE), value)
        SCHED_FIELD("count", Tcl_NewWideIntObj(t->count));
        SCHED_FIELD("over100ms", Tcl_NewWideIntObj(t->slowCount));
        SCHED_FIELD("lastSeconds", Tcl_NewDoubleObj(t->lastSeconds));
        SCHED_FIELD("totalSeconds", Tcl_NewDoubleObj(t->totalSeconds));
        SCHED_FIELD("maxSeconds", Tcl_NewDoubleObj(t->maxSeconds));
        SCHED_FIELD("lastId", Tcl_NewIntObj(t->count == 0 ? -1 : t->lastId));
        SCHED_FIELD("maxId", Tcl_NewIntObj(t->maxSeconds == 0.0 ? -1 : t->maxId));
        SCHED_FIELD("maxObservedAt", Tcl_NewDoubleObj((double)t->maxObservedAt.sec + (double)t->maxObservedAt.usec / 1000000.0));
        SCHED_FIELD("maxCallback", Tcl_NewStringObj(t->maxCallback, TCL_INDEX_NONE));
        SCHED_FIELD("maxCallbackTruncated", Tcl_NewBooleanObj(t->maxCallbackTruncated));
#undef SCHED_FIELD
        Tcl_DictObjPut(NULL, result, Tcl_NewStringObj(names[i], TCL_INDEX_NONE), entry);
    }
    {
        Tcl_Obj *workers = Tcl_NewDictObj(), *queues = Tcl_NewDictObj();

#define SCHED_COUNT(obj, key, value) Tcl_DictObjPut(NULL, obj, Tcl_NewStringObj(key, TCL_INDEX_NONE), Tcl_NewIntObj(value))
        SCHED_COUNT(workers, "current", nThreads);
        SCHED_COUNT(workers, "idle", nIdleThreads);
        SCHED_COUNT(workers, "running", nThreads - nIdleThreads);
        SCHED_COUNT(workers, "peak", peakWorkers);
        SCHED_COUNT(workers, "retained", nRetainedThreads);
        SCHED_COUNT(workers, "temporary", nThreads - nRetainedThreads);
        SCHED_COUNT(workers, "configured", nsconf.sched.threads);
        SCHED_COUNT(queues, "scheduled", nqueue);
        SCHED_COUNT(queues, "waitingWorkers", nWorkerQueue);
        SCHED_COUNT(queues, "peakWaitingWorkers", peakWorkerQueue);
#undef SCHED_COUNT
        Tcl_DictObjPut(NULL, result, NsAtomObj(NS_ATOM_workers), workers);
        Tcl_DictObjPut(NULL, result, NsAtomObj(NS_ATOM_queues), queues);
    }
    Tcl_DictObjPut(NULL, result, Tcl_NewStringObj("lateLogsSuppressed", TCL_INDEX_NONE), Tcl_NewWideIntObj(lateLogsSuppressed));
    Tcl_DictObjPut(NULL, result, Tcl_NewStringObj("callbackLogsSuppressed", TCL_INDEX_NONE), Tcl_NewWideIntObj(callbackLogsSuppressed));
    Ns_MutexUnlock(&lock);
    Tcl_SetObjResult(interp, result);
}



/*
 *----------------------------------------------------------------------
 *
 * Exchange --
 *
 *     Helper function to exchange two events in the global queue,
 *     used in QueueEvent() and DeQueueEvent().
 *
 * Results:
 *     None.
 *
 * Side effects:
 *     Queue elements flipped.
 *
 *----------------------------------------------------------------------
 */

static void Exchange(int i, int j) {
    Event *tmp = queue[i];

    queue[i] = queue[j];
    queue[j] = tmp;
    queue[i]->qid = i;
    queue[j]->qid = j;
}


/*
 *----------------------------------------------------------------------
 *
 * NsInitSched --
 *
 *  Initialize scheduler API.
 *
 * Results:
 *  None.
 *
 * Side effects:
 *  None.
 *
 *----------------------------------------------------------------------
 */

void
NsInitSched(void)
{
    Ns_MutexInit(&lock);
    Ns_MutexSetName(&lock, "ns:sched");
    Ns_CondInit(&schedcond);
    Ns_CondInit(&eventcond);
    Tcl_InitHashTable(&eventsTable, TCL_ONE_WORD_KEYS);
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_After --
 *
 *  Schedule a one-shot event after the specified delay in seconds.
 *
 * Results:
 *  Event id or NS_ERROR if delay is out of range.
 *
 * Side effects:
 *  See Ns_ScheduleProcEx().
 *
 *----------------------------------------------------------------------
 */

int
Ns_After(const Ns_Time *interval, Ns_SchedProc *proc, void *arg, ns_funcptr_t deleteProc)
{
    int result;

    NS_NONNULL_ASSERT(proc != NULL);
    NS_NONNULL_ASSERT(interval != NULL);

    if (interval->sec < 0 || interval->usec < 0) {
        result = (int)NS_ERROR;
    } else {
        result = Ns_ScheduleProcEx(proc, arg, NS_SCHED_ONCE, interval, (Ns_SchedProc *)deleteProc);
    }
    return result;
}

#ifdef NS_WITH_DEPRECATED
/*
 *----------------------------------------------------------------------
 *
 * Ns_ScheduleProc --
 *
 *  Schedule a proc to run at a given interval.
 *
 * Results:
 *  Event id or NS_ERROR if interval is invalid.
 *
 * Side effects:
 *  See Ns_ScheduleProcEx().
 *
 *----------------------------------------------------------------------
 */

int
Ns_ScheduleProc(Ns_SchedProc *proc, void *arg, int thread, int secs)
{
    Ns_Time interval;

    NS_NONNULL_ASSERT(proc != NULL);

    interval.sec = secs;
    interval.usec = 0;
    return Ns_ScheduleProcEx(proc, arg, (thread != 0) ? NS_SCHED_THREAD : 0u,
                             &interval, NULL);
}
#endif


/*
 *----------------------------------------------------------------------
 *
 * Ns_ScheduleDaily --
 *
 *  Schedule a proc to run once a day.
 *
 * Results:
 *  Event id or NS_ERROR if hour and/or minute is out of range.
 *
 * Side effects:
 *  See Ns_ScheduleProcEx
 *
 *----------------------------------------------------------------------
 */

int
Ns_ScheduleDaily(Ns_SchedProc *proc, void *clientData, unsigned int flags,
                 int hour, int minute, Ns_SchedProc *cleanupProc)
{
    int result;

    NS_NONNULL_ASSERT(proc != NULL);

    if (hour > 23 || hour < 0 || minute > 59 || minute < 0) {
        result = (int)NS_ERROR;
    } else {
        Ns_Time interval;

        interval.sec = (hour * 3600) + (minute * 60);
        interval.usec = 0;
        result = Ns_ScheduleProcEx(proc, clientData, flags | NS_SCHED_DAILY,
                                   &interval, cleanupProc);
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_ScheduleWeekly --
 *
 *  Schedule a proc to run once a week.
 *
 * Results:
 *  Event id or NS_ERROR if day, hour, and/or minute is out of range.
 *
 * Side effects:
 *  See Ns_ScheduleProcEx
 *
 *----------------------------------------------------------------------
 */

int
Ns_ScheduleWeekly(Ns_SchedProc *proc, void *clientData, unsigned int flags,
    int day, int hour, int minute, Ns_SchedProc *cleanupProc)
{
    int result;

    NS_NONNULL_ASSERT(proc != NULL);

    if (day < 0 || day > 6 || hour > 23 || hour < 0 || minute > 59 || minute < 0) {
        result = (int)NS_ERROR;
    } else {
        Ns_Time interval;

        interval.sec = (((day * 24) + hour) * 3600) + (minute * 60);
        interval.usec = 0;
        result = Ns_ScheduleProcEx(proc, clientData, flags | NS_SCHED_WEEKLY,
                                   &interval, cleanupProc);
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_ScheduleProcEx --
 *
 *  Schedule a proc to run at a given interval.  The interpretation
 *  of interval (whether iterative, daily, or weekly) is handled
 *  by QueueEvent.
 *
 * Results:
 *  Event ID or NS_ERROR when interval is out of range.
 *
 * Side effects:
 *  Event is allocated, hashed, and queued.
 *
 *----------------------------------------------------------------------
 */

int
Ns_ScheduleProcEx(Ns_SchedProc *proc, void *clientData, unsigned int flags,
                  const Ns_Time *interval, Ns_SchedProc *cleanupProc)
{
    int id;

    NS_NONNULL_ASSERT(proc != NULL);
    NS_NONNULL_ASSERT(interval != NULL);

    if (unlikely(interval->sec < 0 || interval->usec < 0)) {
        id = (int)NS_ERROR;

    } else {
        Event    *ePtr;
        int       isNew;

        ePtr = ns_malloc(sizeof(Event));
        ePtr->flags = flags;
        ePtr->waslate = NS_FALSE;
        ePtr->nextqueue.sec = 0;
        ePtr->nextqueue.usec = 0;
        ePtr->lastqueue.sec = ePtr->laststart.sec = ePtr->lastend.sec = -1;
        ePtr->lastqueue.usec = ePtr->laststart.usec = ePtr->lastend.usec = 0;
        ePtr->interval = *interval;
        ePtr->proc = proc;
        ePtr->deleteProc = cleanupProc;
        ePtr->arg = clientData;

        Ns_MutexLock(&lock);
        if (shutdownPending) {
            id = (int)NS_ERROR;
            ns_free(ePtr);
        } else {
            Ns_Time now;

            do {
                static int nextId = 0;

                id = nextId++;
                if (nextId < 0) {
                    nextId = 0;
                }
                ePtr->hPtr = Tcl_CreateHashEntry(&eventsTable, INT2PTR(id), &isNew);
            } while (isNew == 0);
            Tcl_SetHashValue(ePtr->hPtr, ePtr);
            Ns_GetTime(&now);
            ePtr->id = id;
            ePtr->scheduled = now;
            QueueEvent(ePtr);
        }
        Ns_MutexUnlock(&lock);
    }

    return id;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_Cancel, Ns_UnscheduleProc --
 *
 *      Cancel a previously scheduled event.
 *
 * Results:
 *      Ns_UnscheduleProc:  None.
 *      Ns_Cancel:          NS_TRUE if cancelled, NS_FALSE otherwise.
 *
 * Side effects:
 *      See FreeEvent().
 *
 *----------------------------------------------------------------------
 */

void
Ns_UnscheduleProc(int id)
{
    (void) Ns_Cancel(id);
}

bool
Ns_Cancel(int id)
{
    Event *ePtr = NULL;
    bool   cancelled = NS_FALSE;

    Ns_MutexLock(&lock);
    if (!shutdownPending) {
        Tcl_HashEntry *hPtr = Tcl_FindHashEntry(&eventsTable, INT2PTR(id));

        if (hPtr != NULL) {
            ePtr = Tcl_GetHashValue(hPtr);
            Tcl_DeleteHashEntry(hPtr);
            ePtr->hPtr = NULL;
            if (ePtr->qid > 0) {
                (void) DeQueueEvent(ePtr->qid);
            }
            /* Paused events have no queue position but still own cleanup data.
             * Running events are freed by their executing scheduler thread.
             */
            cancelled = ((ePtr->flags & NS_SCHED_RUNNING) == 0u);
        }
    }
    Ns_MutexUnlock(&lock);
    if (cancelled) {
        FreeEvent(ePtr);
    }
    return cancelled;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_Pause --
 *
 *  Pause a schedule procedure.
 *
 * Results:
 *  NS_TRUE if proc paused, NS_FALSE otherwise.
 *
 * Side effects:
 *  Proc will not run at the next scheduled time.
 *
 *----------------------------------------------------------------------
 */

bool
Ns_Pause(int id)
{
    bool paused = NS_FALSE;

    Ns_MutexLock(&lock);
    if (!shutdownPending) {
        const Tcl_HashEntry *hPtr = Tcl_FindHashEntry(&eventsTable, INT2PTR(id));

        if (hPtr != NULL) {
            Event *ePtr;

            ePtr = Tcl_GetHashValue(hPtr);
            if ((ePtr->flags & NS_SCHED_PAUSED) == 0u) {
                ePtr->flags |= NS_SCHED_PAUSED;
                if (ePtr->qid > 0) {
                    (void) DeQueueEvent(ePtr->qid);
                }
                paused = NS_TRUE;
            }
        }
    }
    Ns_MutexUnlock(&lock);
    return paused;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_Resume --
 *
 *  Resume a scheduled proc.
 *
 * Results:
 *  NS_TRUE if proc resumed, NS_FALSE otherwise.
 *
 * Side effects:
 *  Proc will be rescheduled.
 *
 *----------------------------------------------------------------------
 */

bool
Ns_Resume(int id)
{
    bool resumed = NS_FALSE;

    Ns_MutexLock(&lock);
    if (!shutdownPending) {
        const Tcl_HashEntry *hPtr = Tcl_FindHashEntry(&eventsTable, INT2PTR(id));

        if (hPtr != NULL) {
            Event *ePtr;

            ePtr = Tcl_GetHashValue(hPtr);
            if ((ePtr->flags & NS_SCHED_PAUSED) != 0u) {
                Ns_Time now;

                ePtr->flags &= ~NS_SCHED_PAUSED;
                Ns_GetTime(&now);
                ePtr->scheduled = now;
                QueueEvent(ePtr);
                resumed = NS_TRUE;
            }
        }
    }
    Ns_MutexUnlock(&lock);

    return resumed;
}


/*
 *----------------------------------------------------------------------
 *
 * NsStartSchedShutdown, NsWaitSchedShutdown --
 *
 *  Inititiate and then wait for sched shutdown.
 *
 * Results:
 *  None.
 *
 * Side effects:
 *  May timeout waiting for sched shutdown.
 *
 *----------------------------------------------------------------------
 */

void
NsStartSchedShutdown(void)
{
    Ns_MutexLock(&lock);
    if (running) {
        Ns_Log(Notice, "sched: shutdown pending");
        shutdownPending = NS_TRUE;
        Ns_CondSignal(&schedcond);
    }
    Ns_MutexUnlock(&lock);
}

void
NsWaitSchedShutdown(const Ns_Time *toPtr)
{
    Ns_ReturnCode status;

    Ns_MutexLock(&lock);
    status = NS_OK;
    while (status == NS_OK && running) {
        status = Ns_CondTimedWait(&schedcond, &lock, toPtr);
    }
    Ns_MutexUnlock(&lock);
    if (status != NS_OK) {
        Ns_Log(Warning, "sched: timeout waiting for sched exit"
               " (timeout " NS_TIME_FMT ")",
               (int64_t)nsconf.shutdowntimeout.sec, nsconf.shutdowntimeout.usec);
    } else if (schedThread != NULL) {
        Ns_ThreadJoin(&schedThread, NULL);
    }
}

static bool
Larger(int j, int k)
{
    return (Ns_DiffTime(&queue[j]->nextqueue, &queue[k]->nextqueue, NULL) == 1);
}


#ifndef NS_SCHED_CONSISTENCY_CHECK
static void QueueConsistencyCheck(const char *UNUSED(startMsg), int UNUSED(n), bool UNUSED(runAsserts)) {
}
#else


static void
QueueConsistencyCheck(const char *startMsg, int n, bool runAsserts)
{
    int          k;

    Ns_Log(Notice, "=== %s (%d) ", startMsg, n);

#ifdef NS_SCHED_TRACE_EVENTS
    Event      *ePtr;
    Tcl_DString ds;
    time_t      s;

    Tcl_DStringInit(&ds);

    Ns_DStringPrintf(&ds, "=== %s (%d) ", startMsg, n);
    if (n > 1) {
        s = queue[1]->nextqueue.sec;
    }
    for (k = 1; k <= n; k++) {
        ePtr = queue[k];
        Ns_DStringPrintf(&ds, "[%d] (%p id %d qid %d " NS_TIME_FMT ")  ",
                         k, (void*)ePtr, ePtr->id, ePtr->qid,
                         (int64_t)ePtr->nextqueue.sec, ePtr->nextqueue.usec);
    }
    Ns_Log(Notice, "%s", ds.string);
    Tcl_DStringFree(&ds);
#endif

    /*
     * Check if all parent nodes (k/2) are earlier then the child nodes.
     */
    for (k = 2; k <= n; k++) {
        int  j  = k/2;
        bool ok = !Larger(j, k);

        if (!ok) {
            Ns_Log(Error, "=== %s: parent node [%d] (id %d " NS_TIME_FMT
                   ") is later than child [%d] (id %d " NS_TIME_FMT ")",
                   startMsg,
                   j, queue[j]->id, (int64_t)queue[j]->nextqueue.sec, queue[j]->nextqueue.usec,
                   k, queue[k]->id, (int64_t)queue[k]->nextqueue.sec, queue[k]->nextqueue.usec);
            if (runAsserts) {
                assert(ok);
            }
        }
    }

    /*
     * Check whether all qids correspond to the array position.
     */
    for (k = 1; k <= n; k++) {
        if (queue[k]->qid != k) {
            Ns_Log(Error, "=== %s inconsistent qid on pos %d (id %d): is %d, should be %d",
                   startMsg, k, queue[k]->id, queue[k]->qid, k);
            if (runAsserts) {
                assert(queue[k]->qid == k);
            }
        }
    }
}
#endif


/*
 *----------------------------------------------------------------------
 *
 * QueueEvent --
 *
 *  Add an event to the priority queue heap.
 *
 * Results:
 *  None.
 *
 * Side effects:
 *  SchedThread() may be created and/or signaled.
 *
 *----------------------------------------------------------------------
 */

static void
QueueEvent(Event *ePtr)
{
    if ((ePtr->flags & NS_SCHED_PAUSED) == 0u) {
        long d;

        /*
         * Calculate the time from now in seconds this event should run.
         */
        if ((ePtr->flags & (NS_SCHED_DAILY | NS_SCHED_WEEKLY)) != 0u) {
            struct tm  *tp;
            time_t      secs = ePtr->scheduled.sec;

            tp = ns_localtime(&secs);
            tp->tm_sec = (int)ePtr->interval.sec;
            tp->tm_hour = 0;
            tp->tm_min = 0;
            if ((ePtr->flags & NS_SCHED_WEEKLY) != 0u) {
                tp->tm_mday -= tp->tm_wday;
            }
            /* Let mktime() recompute DST for this (possibly adjusted) date */
            tp->tm_isdst = -1;
            ePtr->nextqueue.sec = mktime(tp);
            ePtr->nextqueue.usec = 0;
            d = Ns_DiffTime(&ePtr->nextqueue, &ePtr->scheduled, NULL);
            Ns_Log(Debug, "SCHED_DAILY: scheduled " NS_TIME_FMT " next " NS_TIME_FMT
                   " diff %ld secdiff %ld",
                   (int64_t)ePtr->scheduled.sec, ePtr->scheduled.usec,
                   (int64_t)ePtr->nextqueue.sec, ePtr->nextqueue.usec,
                   d, (long)ePtr->nextqueue.sec-(long)ePtr->scheduled.sec);

            if (d <= 0) {
                /* Move to next day/week and recompute DST as well. */
                tp->tm_mday += ((ePtr->flags & NS_SCHED_WEEKLY) != 0u) ? 7 : 1;
                tp->tm_isdst = -1;
                ePtr->nextqueue.sec = mktime(tp);
                ePtr->nextqueue.usec = 0;
                Ns_Log(Debug, "SCHED_DAILY: final next " NS_TIME_FMT ,
                       (int64_t)ePtr->nextqueue.sec, ePtr->nextqueue.usec);
            }
            ePtr->scheduled = ePtr->nextqueue;
        } else {
            Ns_Time scheduled_next, now;
            long    cmp;

            /*
             * "scheduled"      : desired time for this run.
             * "scheduled_next" : desired time for the next run.
             */
            scheduled_next = ePtr->scheduled;

            /* Compute planned next run: scheduled + interval */
            ePtr->nextqueue = ePtr->scheduled;
            Ns_IncrTime(&scheduled_next, ePtr->interval.sec, ePtr->interval.usec);

            /*
             * If the job finished before its next nominal start, queue
             * exactly at scheduled_next. Otherwise we'd overlap: push the
             * next run to now + 10ms.
             */
            Ns_GetTime(&now);

            cmp = Ns_DiffTime(&scheduled_next, &now, NULL);

            if (cmp == 1 || cmp == 0) {
                /*
                 * scheduled_next >= now: we are on time or early
                 */
                ePtr->nextqueue = scheduled_next;
            } else {
                /*
                 * scheduled_next < now: we already missed the nominal time
                 */
                ePtr->nextqueue = now;
                Ns_IncrTime(&ePtr->nextqueue, 0, 10000);
                Ns_Log(Debug, "job %d: we missed nominal time", ePtr->id);
            }
            /*Ns_Log(Notice,
                   "QueueEvent id %d: now " NS_TIME_FMT " scheduled " NS_TIME_FMT " nextqueue " NS_TIME_FMT,
                   ePtr->id,
                   (int64_t)now.sec, now.usec,
                   (int64_t)ePtr->scheduled.sec, ePtr->scheduled.usec,
                   (int64_t)ePtr->nextqueue.sec, ePtr->nextqueue.usec);*/

            /* store the nominal time for the NEXT run */
            ePtr->scheduled = scheduled_next;
        }
#if 0
        ns_pause 0
        ns_schedule_proc 1s {ns_log notice ping}
        ns_schedule_proc 1s {ns_sleep 2s}

        ns_schedule_proc 1s {ns_log notice ping}
        ns_schedule_proc 3s {ns_sleep 5s}

        ns_schedule_proc 100ms {ns_sleep 50ms}

        ns_schedule_proc 1s {ns_sleep 2s}
        ns_schedule_proc -thread 1s {ns_sleep 2s}
#endif

        ePtr->qid = ++nqueue;
        /*
         * The queue array is extended if necessary.
         */
        if (maxqueue <= nqueue) {
            maxqueue += 25;
            queue = ns_realloc(queue, sizeof(Event *) * ((size_t)maxqueue + 1u));
        }
        /*
         * Place the new event at the end of the queue array.
         */
        queue[nqueue] = ePtr;

        if (nqueue > 1) {
            int j, k;

            QueueConsistencyCheck("Queue event", nqueue - 1, NS_FALSE);

            /*
             * Bottom-up reheapify: swim up" in the heap.  When a node is
             * larger than its parent, then the nodes have to swapped.
             *
             * In the implementation below, "j" is always k/2 and represents
             * the parent node in the binary tree.
             */
            k = nqueue;
            j = k / 2;
            while (k > 1 && Larger(j, k)) {
                Exchange(j, k);
                k = j;
                j = k / 2;
            }
            QueueConsistencyCheck("Queue event end", nqueue, NS_TRUE);
        }
        Ns_Log(Debug, "QueueEvent (id %d qid %d " NS_TIME_FMT ")",
               ePtr->id, ePtr->qid,
               (int64_t)ePtr->nextqueue.sec, ePtr->nextqueue.usec);

        /*
         * Signal or create the SchedThread if necessary.
         */

        if (running) {
            Ns_CondSignal(&schedcond);
        } else {
            running = NS_TRUE;
            Ns_ThreadCreate(SchedThread, NULL, 0, &schedThread);
        }
    }
}


/*
 *----------------------------------------------------------------------
 *
 * DeQueueEvent --
 *
 *  Remove an event from the priority queue heap.
 *
 * Results:
 *  Pointer to removed event.
 *
 * Side effects:
 *  None.
 *
 *----------------------------------------------------------------------
 */

static Event *
DeQueueEvent(int k)
{
    Event *ePtr;

    Ns_Log(Debug, "DeQueueEvent (id %d qid %d " NS_TIME_FMT ")",
           queue[k]->id, k,
           (int64_t)queue[k]->nextqueue.sec, queue[k]->nextqueue.usec);

    QueueConsistencyCheck("Dequeue event start", nqueue, NS_TRUE);

    /*
     * Remove an element qid (named k in Sedgewick) from the priority queue.
     *
     * 1) Exchange element to be deleted with the node at the end. Now, the
     *    element will violate in most cases the heap order.
     * 2) Sink down the element.
     */

    Exchange(k, nqueue);
    ePtr = queue[nqueue--];
    ePtr->qid = 0;

    for (;;) {
        int j =  2 * k;

        if (j > nqueue) {
            break;
        }

        if (j < nqueue && Larger(j, j+1)) {
            ++j;
        }

        if (!Larger(k, j)) {
            break;
        }
        Exchange(k, j);
        k = j;
    }
    QueueConsistencyCheck("Dequeue event end", nqueue, NS_TRUE);

    return ePtr;
}


/*
 *----------------------------------------------------------------------
 *
 * StartWorkers --
 *
 *      Ensure retained worker capacity and start one-shot overflow workers
 *      for queued callbacks not covered by idle or starting workers. Called
 *      with the scheduler lock held, on threaded dispatch or worker exit.
 *      Does not create workers while shutdown is pending.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Creates detached scheduler workers and reserves their idle counts
 *      before releasing the lock. Retained workers start on the first
 *      threaded dispatch and are replaced when their job limit is reached.
 *      With unlimited retention, workers grow on demand and are not
 *      replaced until more work arrives. Updates worker counts and the
 *      process-lifetime worker peak.
 *
 *----------------------------------------------------------------------
 */

static void
StartWorkers(void)
{
    while (!shutdownPending
           && (nRetainedThreads < nsconf.sched.threads || nWorkerQueue > nIdleThreads)) {
        Worker *worker = ns_malloc(sizeof(Worker));

        worker->id = nextWorkerId++;
        worker->retained = nsconf.sched.threads < 0
            || nRetainedThreads < nsconf.sched.threads;
        if (worker->retained) {
            ++nRetainedThreads;
        }
        ++nIdleThreads;
        ++nThreads;
        if (nThreads > peakWorkers) {
            peakWorkers = nThreads;
        }
        Ns_ThreadCreate(EventThread, worker, 0, NULL);
    }
}


/*
 *----------------------------------------------------------------------
 *
 * EventThread --
 *
 *  Run detached thread events.
 *
 * Results:
 *  None.
 *
 * Side effects:
 *  See FinishEvent().
 *
 *----------------------------------------------------------------------
 */

static void
EventThread(void *arg)
{
    Ns_Time   now, callbackStart, nextNominal;
    Event    *ePtr;
    bool      trackOverrun;
    int       jpt, njobs;
    uintptr_t jobId;
    const Worker worker = *(Worker *)arg;

    ns_free(arg);
    jpt = njobs = worker.retained ? nsconf.sched.jobsperthread : 1;
    jobId = 0u;

    Ns_ThreadSetName("-sched:idle%" PRIuPTR "-", worker.id);
    Ns_Log(Notice, "starting");

    Ns_MutexLock(&lock);
    while (jpt == 0 || njobs > 0) {
        while (firstEventPtr == NULL && !shutdownPending) {
            Ns_CondWait(&eventcond, &lock);
        }
        if (firstEventPtr == NULL) {
            break;
        }
        ePtr = firstEventPtr;
        firstEventPtr = ePtr->nextPtr;
        --nWorkerQueue;
        if (firstEventPtr != NULL) {
            Ns_CondSignal(&eventcond);
        }
        --nIdleThreads;
        Ns_GetTime(&now);
        ePtr->laststart = now;
        RecordSchedTiming(&workerQueueTiming, SchedSeconds(&ePtr->lastqueue, &now), ePtr->id, ePtr);
        trackOverrun = (ePtr->flags & (NS_SCHED_ONCE | NS_SCHED_DAILY | NS_SCHED_WEEKLY)) == 0u;
        nextNominal = ePtr->scheduled;
        Ns_IncrTime(&nextNominal, ePtr->interval.sec, ePtr->interval.usec);
        Ns_MutexUnlock(&lock);

        Ns_ThreadSetName("-sched:%" PRIuPTR ":%" PRIuPTR ":%d-",
                         worker.id, ++jobId, ePtr->id);
        Ns_GetTime(&callbackStart);
        (*ePtr->proc) (ePtr->arg, ePtr->id);
        Ns_GetTime(&now);
        Ns_ThreadSetName("-sched:idle%" PRIuPTR "-", worker.id);

        Ns_MutexLock(&lock);
        RecordSchedTiming(&threadedCallbackTiming, SchedSeconds(&callbackStart, &now), ePtr->id, ePtr);
        if (trackOverrun) {
            RecordSchedTiming(&overrunTiming, SchedSeconds(&nextNominal, &now), ePtr->id, ePtr);
        }
        ++nIdleThreads;
        if (ePtr->hPtr == NULL) {
            Ns_MutexUnlock(&lock);
            FreeEvent(ePtr);
            Ns_MutexLock(&lock);
        } else {
            ePtr->flags &= ~NS_SCHED_RUNNING;
            ePtr->lastend = now;
            /*
             * EventThread triggers QueueEvent() based on lastqueue.
             */
            Ns_Log(Debug, "QueueEvent (%d) based on lastqueue "NS_TIME_FMT" or nextqueue "NS_TIME_FMT,
                   ePtr->id,
                   (int64_t)ePtr->lastqueue.sec, ePtr->lastqueue.usec,
                   (int64_t)ePtr->nextqueue.sec, ePtr->nextqueue.usec
                   );
            QueueEvent(ePtr);
        }
        /* Served given # of jobs in this thread */
        if (jpt != 0 && --njobs <= 0) {
            break;
        }
    }
    --nThreads;
    --nIdleThreads;
    if (worker.retained) {
        --nRetainedThreads;
    }
    Ns_Log(Notice, "exiting, %d threads, %d idle", nThreads, nIdleThreads);

    if (!shutdownPending) {
        StartWorkers();
    }
    Ns_CondSignal(&schedcond);
    Ns_MutexUnlock(&lock);
}


/*
 *----------------------------------------------------------------------
 *
 * FreeEvent --
 *
 *  Free and event after run.
 *
 * Results:
 *  None.
 *
 * Side effects:
 *  Event is freed or re-queued.
 *
 *----------------------------------------------------------------------
 */

static void
FreeEvent(Event *ePtr)
{
    NS_NONNULL_ASSERT(ePtr != NULL);

    if (ePtr->deleteProc != NULL) {
        (*ePtr->deleteProc) (ePtr->arg, ePtr->id);
    }
    ns_free(ePtr);
}

/*
 *----------------------------------------------------------------------
 *
 * NsDStringAppendSchedFlags --
 *
 *      Decode a scheduled flags bitmask into a human‐readable string
 *      of flag names separated by '|' and append it to a Tcl_DString.
 *
 * Returns:
 *      A pointer to the internal string buffer of dsPtr, containing the
 *      appended flag names.
 *
 * Side Effects:
 *      Appends the textual representations of each set flag to the
 *      Tcl_DString, inserting '|' between multiple flags.
 *
 *----------------------------------------------------------------------
 */
static char *
DStringAppendSchedFlags(Tcl_DString *dsPtr, unsigned int flags)
{
    int    count = 0;
    size_t i;
    static const struct {
        unsigned int state;
        const char  *label;
    } options[] = {
        { NS_SCHED_THREAD, "THREAD" },
        { NS_SCHED_ONCE,   "ONCE" },
        { NS_SCHED_DAILY,  "DAILY" },
        { NS_SCHED_WEEKLY, "WEEKLY" },
        { NS_SCHED_PAUSED, "PAUSED" },
        { NS_SCHED_RUNNING, "RUNNING"},
    };

    NS_NONNULL_ASSERT(dsPtr != NULL);

    for (i = 0; i<sizeof(options) / sizeof(options[0]); i++) {
        if ((options[i].state & flags) != 0u) {
            if (count > 0) {
                Tcl_DStringAppend(dsPtr, "|", 1);
            }
            Tcl_DStringAppend(dsPtr, options[i].label, TCL_INDEX_NONE);
            count ++;
        }
    }
    return dsPtr->string;
}

/*
 *----------------------------------------------------------------------
 *
 * SchedThread --
 *
 *  Detached thread to fire events on time.
 *
 * Results:
 *  None.
 *
 * Side effects:
 *  Depends on event procedures.
 *
 *----------------------------------------------------------------------
 */

static void
SchedThread(void *UNUSED(arg))
{
    Ns_Time         now;
    Ns_Time         timeout = {0, 0};
    Event          *ePtr, *readyPtr = NULL;

    (void) Ns_WaitForStartup();

    Ns_ThreadSetName("-sched-");
    Ns_Log(Notice, "sched: starting");

    SchedLock();

    /*
     * For all events whose nextqueue is already in the past (i.e., whose
     * first scheduled time was during long startup), reset their base time to
     * 'now' so they don't appear "late" on the very first run.
     */
    Ns_GetTime(&now);
    for (int i = 1; i <= nqueue; ++i) {
        Event *e = queue[i];

        if (Ns_DiffTime(&e->nextqueue, &now, NULL) <= 0) {
            e->scheduled = now;
            e->nextqueue = now;
            e->lastqueue = now;   /* optional, but keeps things consistent */
        }
    }

    while (!shutdownPending) {

        /*
         * For events ready to run, either create a thread for
         * detached events or add to a list of synchronous events.
         */
        Ns_GetTime(&now);
        while (nqueue > 0 && Ns_DiffTime(&queue[1]->nextqueue, &now, NULL) <= 0) {
            Ns_Time late, tolerate = {0, 100000};  /* 100 ms */

            ePtr = DeQueueEvent(1);

#ifdef NS_SCHED_TRACE_EVENTS
            Ns_Log(Notice, "... dequeue event (id %d) " NS_TIME_FMT,
                   ePtr->id,
                   (int64_t)ePtr->nextqueue.sec, ePtr->nextqueue.usec);
#endif
            Ns_GetTime(&now);
            RecordSchedTiming(&dispatchTiming, SchedSeconds(&ePtr->scheduled, &now), ePtr->id, ePtr);
            RecordSchedTiming(&dispatchDelayTiming, SchedSeconds(&ePtr->nextqueue, &now), ePtr->id, ePtr);
            /*
             * Measure how late we are for THIS execution
             */
            if (Ns_DiffTime(&now, &ePtr->scheduled, &late) == 1) { /* now > scheduled */

                /*Ns_Log(Notice,
                       "at "NS_TIME_FMT ": sched id %d: job started late by %ld.%06ld sec (interval %ld.%06ld sec)",
                       (long long)now.sec, (long)now.usec,
                       ePtr->id,
                       (long)late.sec, (long)late.usec,
                       (long)ePtr->interval.sec, (long)ePtr->interval.usec);*/

                if (Ns_DiffTime(&late, &tolerate, NULL) == 1) { /* late > tolerate */
                    if (!ePtr->waslate && Ns_DiffTime(&now, &nextLateLog, NULL) >= 0) {
                        Tcl_DString ds;
                        const char *flagsString;

                        Tcl_DStringInit(&ds);
                        flagsString = DStringAppendSchedFlags(&ds, ePtr->flags);
                        Ns_Log(Warning,
                               "sched id %d: job started late by %ld.%06ld sec (flags %s, interval %ld.%06ld sec); "
                               "wait-return-late %.6fs (includes condition mutex reacquisition), "
                               "explicit-mutex-acquisition %.6fs, last-nonthread-id %d duration %.6fs; "
                               "dispatch-delay %.6fs, workers %d idle %d worker-queue %d",
                               ePtr->id,
                               (long)late.sec, (long)late.usec,
                               (*flagsString == '\0' ? "none" : flagsString),
                               (long)ePtr->interval.sec, (long)ePtr->interval.usec,
                               wakeReturnTiming.lastSeconds, lockTiming.lastSeconds,
                               callbackTiming.count == 0 ? -1 : callbackTiming.lastId,
                               callbackTiming.lastSeconds, dispatchDelayTiming.lastSeconds,
                               nThreads, nIdleThreads, nWorkerQueue);
                        nextLateLog = now;
                        nextLateLog.sec += 60;
                        Tcl_DStringFree(&ds);
                    } else {
                        ++lateLogsSuppressed;
                    }
                    ePtr->waslate = NS_TRUE;
                } else {
                    /*
                     * Late, but within tolerance: treat as "on time" for
                     * warning purposes.
                     */
                    ePtr->waslate = NS_FALSE;
                }
            } else {
                /*
                 * on time or early
                 */
                ePtr->waslate = NS_FALSE;
            }

            if ((ePtr->flags & NS_SCHED_ONCE) != 0u) {
                Tcl_DeleteHashEntry(ePtr->hPtr);
                ePtr->hPtr = NULL;
            }
            ePtr->lastqueue = now;
            if ((ePtr->flags & NS_SCHED_THREAD) != 0u) {
                ePtr->flags |= NS_SCHED_RUNNING;
                /* laststart is set by the worker, not by dispatch. */
                ePtr->nextPtr = firstEventPtr;
                firstEventPtr = ePtr;
                ++nWorkerQueue;
                if (nWorkerQueue > peakWorkerQueue) {
                    peakWorkerQueue = nWorkerQueue;
                }
            } else {
                ePtr->nextPtr = readyPtr;
                readyPtr = ePtr;
            }
        }

#ifdef NS_SCHED_TRACE_EVENTS
        if (readyPtr != NULL || firstEventPtr != NULL) {
            Ns_Log(Notice, "... dequeuing done ready %p ready-nextPtr %p first %p",
                   (void*)readyPtr, (void*)(readyPtr ? readyPtr->nextPtr : NULL),
                   (void*)firstEventPtr);
        }
#endif

        /*
         * Dispatch any threaded events.
         */

        if (firstEventPtr != NULL) {
            StartWorkers();
            Ns_CondSignal(&eventcond);
        }

        /*
         * Run and re-queue or free synchronous events.
         */

        while ((ePtr = readyPtr) != NULL) {
            Ns_Time diff;
            int callbackId = ePtr->id;
            Ns_Time nextNominal;
            bool logCallback = false;
            bool trackOverrun;

            readyPtr = ePtr->nextPtr;
            Ns_GetTime(&now);
            ePtr->laststart = now;
            ePtr->flags |= NS_SCHED_RUNNING;
            trackOverrun = (ePtr->flags & (NS_SCHED_ONCE | NS_SCHED_DAILY | NS_SCHED_WEEKLY)) == 0u;
            nextNominal = ePtr->scheduled;
            Ns_IncrTime(&nextNominal, ePtr->interval.sec, ePtr->interval.usec);
            Ns_MutexUnlock(&lock);
            (*ePtr->proc) (ePtr->arg, ePtr->id);
            Ns_GetTime(&now);

            (void)Ns_DiffTime(&now, &ePtr->laststart, &diff);

            SchedLock();
            RecordSchedTiming(&callbackTiming, (double)diff.sec + (double)diff.usec / 1000000.0, callbackId, ePtr);
            if (trackOverrun) {
                RecordSchedTiming(&overrunTiming, SchedSeconds(&nextNominal, &now), callbackId, ePtr);
            }
            if (ePtr->hPtr == NULL) {
                /* Capture maximum context before releasing callback data. */
                Ns_MutexUnlock(&lock);
                FreeEvent(ePtr);
                ePtr = NULL;
                SchedLock();
            }
            if (Ns_DiffTime(&diff, &nsconf.sched.maxelapsed, NULL) == 1) {
                if (Ns_DiffTime(&now, &nextCallbackLog, NULL) >= 0) {
                    nextCallbackLog = now;
                    nextCallbackLog.sec += 60;
                    logCallback = true;
                } else {
                    ++callbackLogsSuppressed;
                }
            }
            if (logCallback) {
                Ns_MutexUnlock(&lock);
                Ns_Log(Warning, "sched: excessive time taken by non-threaded proc %d (" NS_TIME_FMT " seconds)",
                       callbackId, (int64_t)diff.sec, diff.usec);
                SchedLock();
            }
            if (ePtr != NULL) {
                ePtr->flags &= ~NS_SCHED_RUNNING;
                ePtr->lastend = now;
                /*
                 * Base repeating thread on the last queue time, and not on
                 * the last endtime to avoid a growing timeshift for events
                 * that should run at fixed intervals.
                 *
                 * SchedThread triggers QueueEvent() based on lastqueue.
                 */
                Ns_Log(Debug, "QueueEvent (%d) based on lastqueue", ePtr->id);
                QueueEvent(ePtr);
            }
        }
        /*
         * Wait for the next ready event.
         */
        if (nqueue == 0) {
            Ns_CondWait(&schedcond, &lock);
            wakeReturnTiming.lastSeconds = 0.0;
        } else if (!shutdownPending) {
            Ns_ReturnCode status;
            Ns_Time baseline;
            int wakeId = queue[1]->id;

            timeout = queue[1]->nextqueue;
            /*Ns_Log(Notice, "after job next queue timeout " NS_TIME_FMT,
                     (int64_t)timeout.sec, timeout.usec);*/
            /* Do not attribute an already-overdue callback deadline to sleep. */
            Ns_GetTime(&baseline);
            if (Ns_DiffTime(&timeout, &baseline, NULL) > 0) {
                baseline = timeout;
            }
            status = Ns_CondTimedWait(&schedcond, &lock, &timeout);
            Ns_GetTime(&now);
            RecordSchedTiming(&wakeReturnTiming, SchedSeconds(&baseline, &now), wakeId, NULL);
            (void)status;
            /*{
                Ns_Time now;
                Ns_GetTime(&now);
                Ns_Log(Notice, "at " NS_TIME_FMT ": CondTimedWait returned %s",
                       (int64_t)now.sec, now.usec, Ns_ReturnCodeString(status));
                       }*/
        }
    }

    /*
     * Wait for any detached event threads to exit
     * and then cleanup the scheduler and signal
     * shutdown complete.
     */

    Ns_Log(Notice, "sched: shutdown started");
    if (nThreads > 0) {
        Ns_Log(Notice, "sched: waiting for %d/%d event threads...",
               nThreads, nIdleThreads);
        Ns_CondBroadcast(&eventcond);
        while (nThreads > 0) {
            (void) Ns_CondTimedWait(&schedcond, &lock, &timeout);
        }
    }
    Ns_MutexUnlock(&lock);
    while (nqueue > 0) {
        FreeEvent(queue[nqueue--]);
    }
    ns_free(queue);
    Tcl_DeleteHashTable(&eventsTable);
    Ns_Log(Notice, "sched: shutdown complete");

    Ns_MutexLock(&lock);
    running = NS_FALSE;
    Ns_CondBroadcast(&schedcond);
    Ns_MutexUnlock(&lock);
}


void
NsGetScheduled(Tcl_DString *dsPtr)
{
    const Tcl_HashEntry *hPtr;
    Tcl_HashSearch       search;

    NS_NONNULL_ASSERT(dsPtr != NULL);

    Ns_MutexLock(&lock);
    hPtr = Tcl_FirstHashEntry(&eventsTable, &search);
    while (hPtr != NULL) {
        const Event *ePtr = Tcl_GetHashValue(hPtr);

        Tcl_DStringStartSublist(dsPtr);
        Ns_DStringPrintf(dsPtr, "%d %d ", ePtr->id, ePtr->flags);
        Ns_DStringAppendTime(dsPtr, &ePtr->interval);
        Tcl_DStringAppend(dsPtr, " ", 1);
        Ns_DStringAppendTime(dsPtr, &ePtr->nextqueue);
        Tcl_DStringAppend(dsPtr, " ", 1);
        Ns_DStringAppendTime(dsPtr, &ePtr->lastqueue);
        Tcl_DStringAppend(dsPtr, " ", 1);
        Ns_DStringAppendTime(dsPtr, &ePtr->laststart);
        Tcl_DStringAppend(dsPtr, " ", 1);
        Ns_DStringAppendTime(dsPtr, &ePtr->lastend);
        Tcl_DStringAppend(dsPtr, " ", 1);
        Ns_GetProcInfo(dsPtr, (ns_funcptr_t)ePtr->proc, ePtr->arg);
        Tcl_DStringEndSublist(dsPtr);
        hPtr = Tcl_NextHashEntry(&search);
    }
    Ns_MutexUnlock(&lock);
}

/*
 * Local Variables:
 * mode: c
 * c-basic-offset: 4
 * fill-column: 78
 * indent-tabs-mode: nil
 * End:
 */
