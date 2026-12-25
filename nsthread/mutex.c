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
 * mutex.c --
 *
 *      Mutex locks with metering.
 */

#include "thread.h"

/*
 * On Windows, Mutex timings can lead to a lock-up during start, when
 * Tcl_GetTime() is used, since the first calls to the mutex are
 * issued from DllMain() at a time before Tcl is initialized. Per
 * default, Windows compilations use the windows-native get time
 * implementation, so it does not harm. However, implementations might
 * choose to compile without mutex timings. In such cases,
 * NS_NO_MUTEX_TIMING should be set during compilation
 */
/*
 * #define NS_NO_MUTEX_TIMING 1
 */

bool NS_mutexlocktrace = NS_FALSE;

/*
 * Keep the exported bool for compatibility. The flag publishes no other
 * state. Do not use Ns_AtomicUint32 here: its fallback uses Ns_MutexLock,
 * which itself consults this flag. The native fallback lock is never held
 * across timing, logging, or any other NaviServer calls.
 */
#if defined(__GCC_ATOMIC_LONG_LOCK_FREE) && __GCC_ATOMIC_LONG_LOCK_FREE == 2 \
    && !defined(NS_ATOMIC_MUTEX_FALLBACK)
# define NS_MUTEX_ATOMIC_COUNTS 1
#endif

#if defined(NS_MUTEX_ATOMIC_COUNTS) && defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) \
    && defined(HAVE_GNU_ATOMIC_UINT64_BUILTINS)
# define NS_MUTEX_ATOMIC_TIMES 1
#endif

#if !defined(NS_TRACE_ATOMIC_BOOL) || !defined(NS_MUTEX_ATOMIC_TIMES)
# ifdef _WIN32
static SRWLOCK traceLock = SRWLOCK_INIT;
# else
static pthread_mutex_t traceLock = PTHREAD_MUTEX_INITIALIZER;
# endif
#endif

bool
Ns_MutexGetLockTrace(void)
{
#ifdef NS_TRACE_ATOMIC_BOOL
    return NsMutexTraceEnabled();
#else
    bool enabled;

# ifdef _WIN32
    AcquireSRWLockShared(&traceLock);
    enabled = NS_mutexlocktrace;
    ReleaseSRWLockShared(&traceLock);
# else
    (void)pthread_mutex_lock(&traceLock);
    enabled = NS_mutexlocktrace;
    (void)pthread_mutex_unlock(&traceLock);
# endif
    return enabled;
#endif
}

void
Ns_MutexSetLockTrace(bool enabled)
{
#ifdef NS_TRACE_ATOMIC_BOOL
    __atomic_store_n(&NS_mutexlocktrace, enabled, __ATOMIC_RELAXED);
#elif defined(_WIN32)
    AcquireSRWLockExclusive(&traceLock);
    NS_mutexlocktrace = enabled;
    ReleaseSRWLockExclusive(&traceLock);
#else
    (void)pthread_mutex_lock(&traceLock);
    NS_mutexlocktrace = enabled;
    (void)pthread_mutex_unlock(&traceLock);
#endif
}


/*
 * The owner serializes increments, including successful try-locks. Only
 * Ns_MutexList reads concurrently, so a relaxed load/store pair suffices
 * without an atomic read-modify-write. Counts publish no other state.
 * Keep unsigned long width. Ns_Atomic* can recurse into Ns_MutexLock on
 * fallback builds, so reuse the native trace lock on older POSIX targets.
 */
static inline unsigned long
MutexCountLoad(unsigned long *countPtr)
{
#ifdef NS_MUTEX_ATOMIC_COUNTS
    return __atomic_load_n(countPtr, __ATOMIC_RELAXED);
#elif defined(_WIN32)
    return (unsigned long)InterlockedCompareExchange((volatile LONG *)countPtr, 0, 0);
#else
    unsigned long value;

    (void)pthread_mutex_lock(&traceLock);
    value = *countPtr;
    (void)pthread_mutex_unlock(&traceLock);
    return value;
#endif
}

static inline void
MutexCountIncr(unsigned long *countPtr)
{
#ifdef NS_MUTEX_ATOMIC_COUNTS
    __atomic_store_n(countPtr, MutexCountLoad(countPtr) + 1ul, __ATOMIC_RELAXED);
#elif defined(_WIN32)
    (void)InterlockedIncrement((volatile LONG *)countPtr);
#else
    (void)pthread_mutex_lock(&traceLock);
    ++*countPtr;
    (void)pthread_mutex_unlock(&traceLock);
#endif
}

/*
 * Only the owner updates timing statistics. Ns_MutexList samples them
 * concurrently, without acquiring the listed mutex. Each component is
 * atomic, but the pair can span updates, particularly at second rollover.
 * On platforms without native atomics reuse the native trace lock, since
 * the generic atomic fallback would recurse into Ns_MutexLock.
 */
#ifdef NS_MUTEX_ATOMIC_TIMES
# define MUTEX_TIME_LOAD(p)     __atomic_load_n((p), __ATOMIC_RELAXED)
# define MUTEX_TIME_STORE(p, v) __atomic_store_n((p), (v), __ATOMIC_RELAXED)
#else
# define MUTEX_TIME_LOAD(p)     (*(p))
# define MUTEX_TIME_STORE(p, v) (*(p) = (v))
# ifdef _WIN32
#  define MutexTimeLock()   AcquireSRWLockExclusive(&traceLock)
#  define MutexTimeUnlock() ReleaseSRWLockExclusive(&traceLock)
# else
#  define MutexTimeLock()   ((void)pthread_mutex_lock(&traceLock))
#  define MutexTimeUnlock() ((void)pthread_mutex_unlock(&traceLock))
# endif
#endif

#ifndef NS_NO_MUTEX_TIMING
static inline void
MutexTimeAdd(Ns_Time *totalPtr, Ns_Time *maxPtr, const Ns_Time *diffPtr)
{
    time_t sec = diffPtr->sec;
    long   usec;

#ifndef NS_MUTEX_ATOMIC_TIMES
    MutexTimeLock();
#endif
    /* Both inputs are normalized and nonnegative. At most one carry. */
    usec = MUTEX_TIME_LOAD(&totalPtr->usec) + diffPtr->usec;
    if (unlikely(usec >= 1000000L)) {
        usec -= 1000000L;
        ++sec;
    }
    if (unlikely(sec != 0)) {
        MUTEX_TIME_STORE(&totalPtr->sec, MUTEX_TIME_LOAD(&totalPtr->sec) + sec);
    }
    MUTEX_TIME_STORE(&totalPtr->usec, usec);

    if (maxPtr != NULL) {
        const time_t maxSec = MUTEX_TIME_LOAD(&maxPtr->sec);

        if (diffPtr->sec > maxSec
            || (diffPtr->sec == maxSec && diffPtr->usec > MUTEX_TIME_LOAD(&maxPtr->usec))) {
            MUTEX_TIME_STORE(&maxPtr->sec, diffPtr->sec);
            MUTEX_TIME_STORE(&maxPtr->usec, diffPtr->usec);
        }
    }
#ifndef NS_MUTEX_ATOMIC_TIMES
    MutexTimeUnlock();
#endif
}
#endif

/*
 * The following structure defines a mutex with
 * string name and lock and busy counters.
 */

#ifndef NS_NO_MUTEX_TIMING
/* Fixed-size summary: never allocate or write logs at a condition release. */
typedef struct HoldTrace {
    Ns_Time max;
    Ns_Time total;
    uint64_t count;
    char thread[NS_THREAD_NAMESIZE+1];
} HoldTrace;
#endif

typedef struct Mutex {
    void            *lock;
    struct Mutex    *nextPtr;
    uintptr_t        id;
    unsigned long    nlock;
    unsigned long    nbusy;
    Ns_Time          start_time;
    Ns_Time          total_waiting_time;
    Ns_Time          max_waiting_time;
    Ns_Time          total_lock_time;
#ifndef NS_NO_MUTEX_TIMING
    HoldTrace        pending;
#endif
    char             name[NS_THREAD_NAMESIZE+1];
} Mutex;

#define GETMUTEX(mutex, caller) (*(mutex) != NULL ? ((Mutex *)*(mutex)) : GetMutex((mutex), (caller)))

static Mutex *GetMutex(Ns_Mutex *mutex, const char *caller)
    NS_GNUC_NONNULL(1,2) NS_GNUC_RETURNS_NONNULL;
#ifndef NS_NO_MUTEX_TIMING
static void RecordHoldTime(Mutex *mutexPtr, Ns_Time *diffPtr) NS_GNUC_NONNULL(1,2);
static void TraceHoldTime(const Mutex *mutexPtr, const Ns_Time *diffPtr) NS_GNUC_NONNULL(1,2);
#endif

static Mutex *firstMutexPtr = NULL;


/*
 *----------------------------------------------------------------------

 * Ns_MutexInit --
 *
 *      Mutex initialization, often called the first time a mutex
 *      is locked.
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
Ns_MutexInit(Ns_Mutex *mutex)
{
    Mutex *mutexPtr;
    static uintptr_t nextid = 0u;

    NS_NONNULL_ASSERT(mutex != NULL);

    mutexPtr = ns_calloc(1u, sizeof(Mutex));
    mutexPtr->lock = NsLockAlloc();
    Ns_MasterLock();
    mutexPtr->nextPtr = firstMutexPtr;
    firstMutexPtr = mutexPtr;
    mutexPtr->id = nextid++;

    mutexPtr->name[0] = 'm';
    mutexPtr->name[1] = 'u';
    (void) ns_uint64toa(&mutexPtr->name[2], (uint64_t)mutexPtr->id);

    Ns_MasterUnlock();
    /*fprintf(stderr, "=== created mutex %ld name %s\n", mutexPtr->id, mutexPtr->name);*/
    *mutex = (Ns_Mutex) mutexPtr;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_MutexSetName, Ns_MutexSetName2 --
 *
 *      Update the string name of a mutex.  Ns_MutexSetName2 produces a name
 *      based on the two string components and concatenates these with a colon
 *      (":").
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
Ns_MutexSetName(Ns_Mutex *mutex, const char *name)
{
    NS_NONNULL_ASSERT(mutex != NULL);
    NS_NONNULL_ASSERT(name != NULL);

    Ns_MutexSetName2(mutex, name, NULL);
}

void
Ns_MutexSetName2(Ns_Mutex *mutex, const char *prefix, const char *name)
{
    Mutex  *mutexPtr;
    size_t  prefixLength, nameLength;
    char   *p;

    NS_NONNULL_ASSERT(mutex != NULL);
    NS_NONNULL_ASSERT(prefix != NULL);

    prefixLength = strlen(prefix);
    if (prefixLength > NS_THREAD_NAMESIZE - 1) {
        prefixLength = NS_THREAD_NAMESIZE - 1;
        nameLength = 0u;
    } else if (name != NULL) {
        nameLength = strlen(name);
        if ((nameLength + prefixLength + 1) > NS_THREAD_NAMESIZE) {
            nameLength = NS_THREAD_NAMESIZE - prefixLength - 1;
        }
    } else {
        nameLength = 0u;
    }

    if (*mutex == NULL) {
        Ns_MutexInit(mutex);
    }
    mutexPtr = (Mutex *)*mutex;
    assert(mutexPtr != NULL);

    Ns_MasterLock();
    p = mutexPtr->name;
    memcpy(p, prefix, prefixLength + 1u);
    if (name != NULL) {
        p += prefixLength;
        *p++ = ':';
        assert(name != NULL);
        memcpy(p, name, nameLength + 1u);
    }
    Ns_MasterUnlock();

    //fprintf(stderr, "=== renaming mutex %ld to %s\n", mutexPtr->id, mutexPtr->name);
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_MutexDestroy --
 *
 *      Mutex destroy.  Note this routine is not used very often
 *      as mutexes normally exists in memory until the process exits.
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
Ns_MutexDestroy(Ns_Mutex *mutex)
{
    Mutex        *mutexPtr = (Mutex *) *mutex;

    if (mutexPtr != NULL) {
        Mutex  **mutexPtrPtr;

        NsLockFree(mutexPtr->lock);
        Ns_MasterLock();
        mutexPtrPtr = &firstMutexPtr;
        while ((*mutexPtrPtr) != mutexPtr) {
            mutexPtrPtr = &(*mutexPtrPtr)->nextPtr;
        }
        *mutexPtrPtr = mutexPtr->nextPtr;
        Ns_MasterUnlock();
        ns_free(mutexPtr);
        *mutex = NULL;
    }
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_MutexLock --
 *
 *      Lock a mutex, tracking the number of locks and the number of
 *      which were not acquired immediately.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Thread may be suspended if the lock is held.
 *
 *----------------------------------------------------------------------
 */

void
Ns_MutexLock(Ns_Mutex *mutex)
{
    Mutex *mutexPtr;
#ifndef NS_NO_MUTEX_TIMING
    Ns_Time startTime;

    Ns_GetTime(&startTime);
#endif

    NS_NONNULL_ASSERT(mutex != NULL);

    mutexPtr = GETMUTEX(mutex, "Ns_MutexLock");
    assert(mutexPtr != NULL);
    if (unlikely(!NsLockTry(mutexPtr->lock))) {
        NsLockSet(mutexPtr->lock);

#ifndef NS_NO_MUTEX_TIMING
        {
            Ns_Time endTime, diffTime;
            long    delta;

            /*
             * Measure total and max waiting time for busy mutex locks.
             */
            Ns_GetTime(&endTime);
            delta = Ns_DiffTime(&endTime, &startTime, &diffTime);

            /*
             * The mutex has now been acquired. Use the acquisition time as the
             * beginning of the lock-held interval; the preceding interval was
             * accounted for as waiting time.
             */
            startTime = endTime;

            if (likely(delta >= 0)) {
                MutexTimeAdd(&mutexPtr->total_waiting_time, &mutexPtr->max_waiting_time,
                             &diffTime);

                if (NsMutexShouldTrace(&diffTime)) {
                    fprintf(stderr, "[%s] Mutex lock %s: wait duration " NS_TIME_FMT "\n",
                            Ns_ThreadGetName(), mutexPtr->name, (int64_t)diffTime.sec, diffTime.usec);
                }
            } else {
                fprintf(stderr, "[%s] Mutex lock %s warning: wait duration " NS_TIME_FMT " is negative\n",
                        Ns_ThreadGetName(), mutexPtr->name, (int64_t)diffTime.sec, diffTime.usec);
            }
        }
#endif
        MutexCountIncr(&mutexPtr->nbusy);
    }
#ifndef NS_NO_MUTEX_TIMING
    mutexPtr->start_time = startTime;
#endif
    MutexCountIncr(&mutexPtr->nlock);

}


/*
 *----------------------------------------------------------------------
 *
 * Ns_MutexTryLock --
 *
 *      Attempt to lock a mutex.
 *
 * Results:
 *      NS_OK if locked, NS_TIMEOUT if lock already held.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

Ns_ReturnCode
Ns_MutexTryLock(Ns_Mutex *mutex)
{
    Mutex *mutexPtr;

    NS_NONNULL_ASSERT(mutex != NULL);

    mutexPtr = GETMUTEX(mutex, "Ns_MutexTryLock");
    if (!NsLockTry(mutexPtr->lock)) {
        return NS_TIMEOUT;
    }
#ifndef NS_NO_MUTEX_TIMING
    Ns_GetTime(&mutexPtr->start_time);
#endif
    MutexCountIncr(&mutexPtr->nlock);
    return NS_OK;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_MutexUnlock --
 *
 *      Unlock a mutex.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Other waiting thread, if any, is resumed.
 *
 *----------------------------------------------------------------------
 */

void
Ns_MutexUnlock(Ns_Mutex *mutex)
{
    Mutex *mutexPtr = (Mutex *) *mutex;

#ifndef NS_NO_MUTEX_TIMING
    Ns_Time diff;
    HoldTrace pending;

    RecordHoldTime(mutexPtr, &diff);
    /* Copy while owning the mutex; another owner can start a new summary
     * as soon as we release it. Emit only the private snapshot afterwards. */
    pending.count = mutexPtr->pending.count;
    if (pending.count != 0u) {
        pending = mutexPtr->pending;
        memset(&mutexPtr->pending, 0, sizeof(mutexPtr->pending));
    }
#endif

    NsLockUnset(mutexPtr->lock);

#ifndef NS_NO_MUTEX_TIMING
    TraceHoldTime(mutexPtr, &diff);
    if (pending.count != 0u) {
        fprintf(stderr, "[%s] Mutex unlock %s: lock duration " NS_TIME_FMT
                " (deferred condition-wait holds %" PRIu64 ", total " NS_TIME_FMT ")\n",
                pending.thread, mutexPtr->name,
                (int64_t)pending.max.sec, pending.max.usec,
                pending.count, (int64_t)pending.total.sec, pending.total.usec);
    }
#endif

#ifdef NS_MUTEX_NAME_DEBUG
    /*
     * In case we find a mutex with the name starting with 'mu[0-9]', produce
     * a crash.  We assume here, that the user does not name mutexes like
     * this. However, this should NOT be active in production environments.
     */
    if (mutexPtr->name[0] == 'm'
        && mutexPtr->name[1] == 'u'
        && mutexPtr->name[2] >= '0'
        && mutexPtr->name[2] <= '9'
        ) {
        char *p = NULL;

        fprintf(stderr, "anonymous mutex: with id %ld name %s\n", mutexPtr->id, mutexPtr->name);
        *p = 'a';
    }
#endif

}


#ifndef NS_NO_MUTEX_TIMING
/*
 * Account only while the caller owns the mutex. In particular, a pthread
 * condition wait releases it without passing through Ns_MutexUnlock(). Finish
 * that held interval before waiting, and start a fresh one after reacquisition.
 * No timestamp saved across the wait may be stored in the shared Mutex: other
 * owners can acquire the mutex while this thread sleeps.
 */
static void
RecordHoldTime(Mutex *mutexPtr, Ns_Time *diffPtr)
{
    Ns_Time now;

    Ns_GetTime(&now);
    if (likely(Ns_DiffTime(&now, &mutexPtr->start_time, diffPtr) >= 0)) {
        MutexTimeAdd(&mutexPtr->total_lock_time, NULL, diffPtr);
    } else {
        fprintf(stderr, "Mutex: ignoring negative hold time " NS_TIME_FMT "\n",
                (int64_t)diffPtr->sec, diffPtr->usec);
    }
}

static void
TraceHoldTime(const Mutex *mutexPtr, const Ns_Time *diffPtr)
{
    if (NsMutexShouldTrace(diffPtr)) {
        fprintf(stderr, "[%s] Mutex unlock %s: lock duration " NS_TIME_FMT "\n",
                Ns_ThreadGetName(), mutexPtr->name, (int64_t)diffPtr->sec, diffPtr->usec);
    }
}

void
NsMutexCondWaitBegin(Ns_Mutex *mutex)
{
    Mutex   *mutexPtr = (Mutex *) *mutex;
    Ns_Time  diff;

    RecordHoldTime(mutexPtr, &diff);
    /*
     * pthread_cond_wait must atomically release and wait. Logging here would
     * extend the held interval; unlocking just to log could lose a wakeup.
     * Keep a bounded summary instead, drained after a real unlock by any owner.
     * If there is no later unlock the diagnostic remains pending. The thread
     * name is copied, so its owner can rename itself or exit before the flush.
     */
    if (NsMutexShouldTrace(&diff)) {
        HoldTrace *pendingPtr = &mutexPtr->pending;

        ++pendingPtr->count;
        Ns_IncrTime(&pendingPtr->total, diff.sec, diff.usec);
        if (Ns_DiffTime(&diff, &pendingPtr->max, NULL) > 0) {
            const char *name = Ns_ThreadGetName();
            size_t length = strlen(name);

            pendingPtr->max = diff;
            if (length > NS_THREAD_NAMESIZE) {length = NS_THREAD_NAMESIZE;}
            memcpy(pendingPtr->thread, name, length);
            pendingPtr->thread[length] = '\0';
        }
    }
}

void
NsMutexCondWaitEnd(Ns_Mutex *mutex)
{
    Mutex *mutexPtr = (Mutex *) *mutex;

    Ns_GetTime(&mutexPtr->start_time);
}
#endif


/*
 *----------------------------------------------------------------------
 *
 * Ns_MutexList --
 *
 *      Append info on each lock.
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
Ns_MutexList(Tcl_DString *dsPtr)
{
    Mutex *mutexPtr;
    char buf[200];

    Ns_MasterLock();
    for (mutexPtr = firstMutexPtr; mutexPtr != NULL; mutexPtr = mutexPtr->nextPtr) {
        char   *p = buf;
        Ns_Time wait, maxWait, held;

        Tcl_DStringStartSublist(dsPtr);
        Tcl_DStringAppendElement(dsPtr, mutexPtr->name);
        Tcl_DStringAppendElement(dsPtr, ""); /* unused? */
        /* The fixed-width numeric fields fit in buf, including their separators. */
        *p++ = ' ';
        p += ns_uint64toa(p, (uint64_t)mutexPtr->id);
        *p++ = ' ';
        p += ns_uint64toa(p, (uint64_t)MutexCountLoad(&mutexPtr->nlock));
        *p++ = ' ';
        p += ns_uint64toa(p, (uint64_t)MutexCountLoad(&mutexPtr->nbusy));
#ifndef NS_MUTEX_ATOMIC_TIMES
        MutexTimeLock();
#endif
        wait.sec = MUTEX_TIME_LOAD(&mutexPtr->total_waiting_time.sec);
        wait.usec = MUTEX_TIME_LOAD(&mutexPtr->total_waiting_time.usec);
        maxWait.sec = MUTEX_TIME_LOAD(&mutexPtr->max_waiting_time.sec);
        maxWait.usec = MUTEX_TIME_LOAD(&mutexPtr->max_waiting_time.usec);
        held.sec = MUTEX_TIME_LOAD(&mutexPtr->total_lock_time.sec);
        held.usec = MUTEX_TIME_LOAD(&mutexPtr->total_lock_time.usec);
#ifndef NS_MUTEX_ATOMIC_TIMES
        MutexTimeUnlock();
#endif
        snprintf(p, sizeof(buf) - (size_t)(p - buf),
                 " " NS_TIME_FMT " " NS_TIME_FMT " " NS_TIME_FMT,
                 (int64_t)wait.sec, wait.usec,
                 (int64_t)maxWait.sec, maxWait.usec,
                 (int64_t)held.sec, held.usec);
        Tcl_DStringAppend(dsPtr, buf, TCL_INDEX_NONE);
        Tcl_DStringEndSublist(dsPtr);
    }
    Ns_MasterUnlock();
}


/*
 *----------------------------------------------------------------------
 *
 * NsMutexInitNext --
 *
 *      Initialize and name the next internal mutex.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Given counter is updated.
 *
 *----------------------------------------------------------------------
 */

void
NsMutexInitNext(Ns_Mutex *mutex, const char *prefix, uintptr_t *nextPtr)
{
    uintptr_t id;
    char buf[NS_THREAD_NAMESIZE];
    char idBuffer[TCL_INTEGER_SPACE];

    NS_NONNULL_ASSERT(mutex != NULL);
    NS_NONNULL_ASSERT(prefix != NULL);
    NS_NONNULL_ASSERT(nextPtr != NULL);

    Ns_MasterLock();
    id = *nextPtr;
    *nextPtr = id + 1u;
    Ns_MasterUnlock();
    (void)ns_uint64toa(idBuffer, (uint64_t)id);
    snprintf(buf, sizeof(buf), "ns:%s:%s", prefix, idBuffer);
    Ns_MutexInit(mutex);
    Ns_MutexSetName(mutex, buf);
}


/*
 *----------------------------------------------------------------------
 *
 * NsGetLock --
 *
 *      Return the private lock pointer for an Ns_Mutex.
 *
 * Results:
 *      Pointer to lock.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

void *
NsGetLock(Ns_Mutex *mutex)
{
    Mutex *mutexPtr;

    NS_NONNULL_ASSERT(mutex != NULL);

    mutexPtr = GETMUTEX(mutex, "NsGetLock");
    assert(mutexPtr != NULL);

    return mutexPtr->lock;
}


/*
 *----------------------------------------------------------------------
 *
 * GetMutex --
 *
 *      Cast an Ns_Mutex to a Mutex, initializing if needed.
 *
 * Results:
 *      Pointer to Mutex.
 *
 * Side effects:
 *      Mutex is initialized the first time.
 *
 *----------------------------------------------------------------------
 */

static Mutex *
GetMutex(Ns_Mutex *mutex, const char *caller)
{
    NS_NONNULL_ASSERT(mutex != NULL);

    if (*mutex == NULL) {
        fprintf(stderr, "[%s] Warning: %s: called with uninitialized lock pointer. "
                "This should not happen, call Ns_MutexInit() before this call\n",
                Ns_ThreadGetName(), caller);
        //{char *p = NULL; *p = 0;}
        //Ns_MutexInit(mutex);
    }

    Ns_MasterLock();
    if (*mutex == NULL) {
        Ns_MutexInit(mutex);
    }
    Ns_MasterUnlock();
    return (Mutex *) *mutex;
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_MutexGetName --
 *
 *      Obtain the name of a mutex.
 *
 * Results:
 *      String name of the mutex.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
const char *
Ns_MutexGetName(Ns_Mutex *mutex)
{
    Mutex *mutexPtr;

    NS_NONNULL_ASSERT(mutex != NULL);

    mutexPtr = GETMUTEX(mutex, "Ns_MutexGetName");
    return mutexPtr->name;
}

/*
 * Local Variables:
 * mode: c
 * c-basic-offset: 4
 * fill-column: 78
 * indent-tabs-mode: nil
 * End:
 */
