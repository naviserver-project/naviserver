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
 * log.c --
 *
 *      Manage the global system log file.
 */

#include "nsd.h"

#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include "rapidhash.h"
#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC diagnostic pop
#endif

#define COLOR_BUFFER_SIZE 255u
#define TIME_BUFFER_SIZE 100u

/*
 * The following define available flags bits.
 */

#define LOG_ROLL        0x0001u
#define LOG_EXPAND      0x0002u
#define LOG_SEC         0x0004u
#define LOG_USEC        0x0008u
#define LOG_USEC_DIFF   0x0010u
#define LOG_THREAD      0x0020u
#define LOG_COLORIZE    0x0040u
#define LOG_RELATIVE    0x0080u
#define LOG_DEDUPLICATE 0x0100u

/*
 * The following struct represents a log entry header as stored in the
 * per-thread cache. It is followed by a variable-length log string as
 * passed by the caller (format expanded).
 */

typedef struct LogEntry {
    Ns_LogSeverity   severity;  /* Entry's severity */
    Ns_Time          stamp;     /* Timestamp of the entry */
    size_t           offset;    /* Offset into the text buffer */
    size_t           length;    /* Length of the log message */
    struct LogEntry *nextPtr;   /* Next in the list of entries */
} LogEntry;

/*
 * The following struct represents one registered log callback.
 * Log filters are used to produce log lines into the log sinks
 * and are invoked one by one for every log entry in the cache.
 * Each filter (usually) maintain its own log sink.
 */

typedef struct LogFilter {
    Ns_LogFilter      *proc;        /* User-given function for generating logs */
    Ns_FreeProc       *freeArgProc; /* User-given function to free passed arg */
    void              *arg;         /* Argument passed to proc and free */
    int                refcnt;      /* Number of active callbacks */
    int                waiters;     /* Unregister callers waiting for callbacks */
    bool               removed;     /* Skip callbacks; reclaim when no users remain */
    struct LogFilter  *nextPtr;     /* Maintains double linked list */
    struct LogFilter  *prevPtr;
} LogFilter;

typedef struct LogInvocation {
    LogFilter            *filterPtr;
    struct LogInvocation *prevPtr;
} LogInvocation;

/*
 * The following struct maintains per-thread cached log entries.
 * The cache is a simple dynamic string where variable-length
 * LogEntry'ies (see below) are appended, one after another.
 */

typedef struct LogCache {
    bool        hold;         /* Flag: keep log entries in cache */
    bool        inTclLog;     /* Tcl log callback is active on this thread */
    bool        finalizing;   /* Flag: log is finalizing, no more ops allowed */
    int         count;        /* Number of entries held in the cache */
    time_t      gtime;        /* For GMT time calculation */
    time_t      ltime;        /* For local time calculations */
    char        gbuf[TIME_BUFFER_SIZE];    /* Buffer for GMT time string rep */
    char        lbuf[TIME_BUFFER_SIZE];    /* Buffer for local time string rep */
    size_t      gbufSize;
    size_t      lbufSize;
    LogEntry   *firstEntry;   /* First in the list of log entries */
    LogEntry   *currentEntry; /* Current in the list of log entries */
    Tcl_DString buffer;       /* The log entries cache text-cache */
    char        threadToken[64]; /* Preformatted [PID.OS-TID] or pthread fallback. */
    TCL_SIZE_T  threadTokenLength;
    bool        mappingChecked; /* Optional host identity has been attempted. */
} LogCache;

static LogEntry *LogEntryGet(const LogCache *cachePtr) NS_GNUC_NONNULL(1);
static void LogEntryFree(const LogCache *cachePtr, LogEntry *logEntryPtr)  NS_GNUC_NONNULL(1,2);

#if !defined(NS_THREAD_LOCAL)
static void LogEntriesFree(void *arg);
#endif

/*
 * Local functions defined in this file
 */

static void LogFilterUpdateMode(void);
static void LogFilterDetach(LogFilter *filterPtr) NS_GNUC_NONNULL(1);
static void LogFilterFree(LogFilter *filterPtr) NS_GNUC_NONNULL(1);

static Ns_TlsCleanup FreeCache;
static Ns_ThreadProc LogThreadInitialize;
static bool LogThreadHostIds(const char *path, uint64_t tid, uint64_t *pidPtr,
                            uint64_t *tidPtr) NS_GNUC_NONNULL(1,3,4);
static
#ifndef NS_TCL_PRE9
 TCL_NORETURN1
#endif
Tcl_PanicProc Panic NS_GNUC_PRINTF(1, 2);


static Ns_LogFilter LogToFile;
static Ns_LogFilter LogToTcl;
static Ns_LogFilter LogToDString;

static TCL_OBJCMDPROC_T LogCtlSeverityObjCmd;
static TCL_OBJCMDPROC_T LogCtlGrepObjCmd;

static LogCache* GetCache(void)
    NS_GNUC_RETURNS_NONNULL;

static int GetSeverityFromObj(Tcl_Interp *interp, Tcl_Obj *objPtr,
                              void **addrPtrPtr)
    NS_GNUC_NONNULL(1,2,3);

static void  LogFlush(LogCache *cachePtr, LogFilter *listPtr, int count,
                      bool trunc, bool locked)
    NS_GNUC_NONNULL(1);

static Ns_LogCallbackProc LogOpen;
static Ns_LogCallbackProc LogClose;

static char* LogTime(LogCache *cachePtr, const Ns_Time *timePtr, bool gmt)
    NS_GNUC_NONNULL(1,2);

static Tcl_Obj *LogStats(void);

static char *LogSeverityColor(char *buffer, Ns_LogSeverity severity)
    NS_GNUC_NONNULL(1);

/*
 * Static variables defined in this file
 */

static Ns_Tls       tls;
static Ns_Tls       invocationTls; /* Callback stack, also during cache cleanup */
#if !defined(NS_THREAD_LOCAL)
static Ns_Tls       tlsEntry;
#endif
static Ns_Mutex     lock = NULL;
static Ns_Cond      cond = NULL;

static bool         logOpenCalled = NS_FALSE;
static const char  *logfileName = NULL;
static const char  *rollfmt = NULL;
static unsigned int flags = 0u;
static const char *hostProcPath;
static Ns_AtomicUint32 hostProcEnabled;
static TCL_SIZE_T   maxbackup;

static LogFilter   *filters;
/* True only for the immutable built-in stderr sink, with no other nodes. */
static Ns_AtomicUint32 defaultOnly;
static const char  *const filterType = "ns:logfilter";
static const char  *const severityType = "ns:logseverity";

static const unsigned char LOG_COLOREND[]   = { 0x1bu, UCHAR('['), UCHAR('0'), UCHAR('m'), 0u };
static const unsigned char LOG_COLORSTART[] = { 0x1bu, UCHAR('['), 0u };

typedef enum {
    COLOR_NONE    = 0u,
    COLOR_BLACK   = 30u,
    COLOR_RED     = 31u,
    COLOR_GREEN   = 32u,
    COLOR_YELLOW  = 33u,
    COLOR_BLUE    = 34u,
    COLOR_MAGENTA = 35u,
    COLOR_CYAN    = 36u,
    COLOR_GRAY    = 37u,
    COLOR_DEFAULT = 39u
} LogColor;

typedef enum {
    COLOR_NORMAL = 0u,
    COLOR_BRIGHT = 1u
} LogColorIntensity;

static LogColor prefixColor = COLOR_GREEN;
static LogColorIntensity prefixIntensity = COLOR_NORMAL;

static Ns_ObjvTable colors[] = {
    {"black",    COLOR_BLACK},
    {"red",      COLOR_RED},
    {"green",    COLOR_GREEN},
    {"yellow",   COLOR_YELLOW},
    {"blue",     COLOR_BLUE},
    {"magenta",  COLOR_MAGENTA},
    {"cyan",     COLOR_CYAN},
    {"gray",     COLOR_GRAY},
    {"default",  COLOR_DEFAULT},
    {NULL,       0u}
};

static Ns_ObjvTable intensities[] = {
    {"normal",   COLOR_NORMAL},
    {"bright",   COLOR_BRIGHT},
    {NULL,       0u}
};

/*
 * The following table defines the default settings
 * for log severities. The order is important: keep
 * it in sync with the Ns_LogSeverity enum.
 *
 * "640 (slots) should be enough for everyone..."
 */

static struct {
    const char       *label;
    bool              defaultEnabled;
    LogColor          color;
    LogColorIntensity intensity;
} severityConfig[640] = {
    { "Notice",     NS_TRUE,  COLOR_DEFAULT, COLOR_NORMAL },
    { "Warning",    NS_TRUE,  COLOR_DEFAULT, COLOR_BRIGHT },
    { "Error",      NS_TRUE,  COLOR_RED,     COLOR_BRIGHT },
    { "Fatal",      NS_TRUE,  COLOR_RED,     COLOR_BRIGHT },
    { "Bug",        NS_TRUE,  COLOR_RED,     COLOR_BRIGHT },
    { "Debug",      NS_FALSE, COLOR_BLUE,    COLOR_NORMAL },
    { "Deprecated", NS_TRUE,  COLOR_MAGENTA, COLOR_NORMAL },
    { "Dev",        NS_FALSE, COLOR_GREEN,   COLOR_NORMAL },
    { "Security",   NS_TRUE,  COLOR_MAGENTA, COLOR_BRIGHT }
};

/*
 * The enabled flag controls filtering only. It does not publish severity
 * metadata, so relaxed access suffices. Keep counters on separate storage.
 */
static Ns_AtomicUint32 severityEnabled[sizeof(severityConfig) / sizeof(severityConfig[0])];
static Ns_AtomicUint64 severityCounts[sizeof(severityConfig) / sizeof(severityConfig[0])];

static const Ns_LogSeverity severityMaxCount = (Ns_LogSeverity)(sizeof(severityConfig) / sizeof(severityConfig[0]));
static Ns_LogSeverity severityIdx = 0;

static Tcl_HashTable severityTable; /* Map severity names to indexes for Tcl. */



/*
 *----------------------------------------------------------------------
 *
 * NsInitLog --
 *
 *      Initialize the log API and TLS slot.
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
NsInitLog(void)
{
    Tcl_HashEntry *hPtr;
    char           buf[21];
    int            isNew;
    Ns_LogSeverity i;

    for (i = 0; i < severityMaxCount; ++i) {
        Ns_AtomicUint32Init(&severityEnabled[i], severityConfig[i].defaultEnabled ? 1u : 0u);
        Ns_AtomicUint64Init(&severityCounts[i], 0u);
    }
    Ns_AtomicUint32Init(&hostProcEnabled, 0u);
    Ns_MutexSetName(&lock, "ns:log");
    Ns_CondInit(&cond);

    Ns_AtomicUint32Init(&defaultOnly, 0u);
    Ns_TlsAlloc(&tls, FreeCache);
    Ns_TlsAlloc(&invocationTls, NULL);
#if !defined(NS_THREAD_LOCAL)
    Ns_TlsAlloc(&tlsEntry, LogEntriesFree);
#endif
    Tcl_InitHashTable(&severityTable, TCL_STRING_KEYS);

    Tcl_SetPanicProc(Panic);
    Ns_AddLogFilter(LogToFile, INT2PTR(STDERR_FILENO), NULL);

    /*
     * Initialize the entire space with backwards-compatible integer keys.
     */
    for (i = PredefinedLogSeveritiesCount; i < severityMaxCount; i++) {
        (void) ns_uint32toa(buf, (uint32_t)i);
        hPtr = Tcl_CreateHashEntry(&severityTable, buf, &isNew);
        Tcl_SetHashValue(hPtr, INT2PTR(i));
        severityConfig[i].label = Tcl_GetHashKey(&severityTable, hPtr);
    }

    /*
     * Initialize the built-in severities and lowercase aliases.
     */
    for (i = 0; i < PredefinedLogSeveritiesCount; i++) {
        size_t labelLength;

        (void) Ns_CreateLogSeverity(severityConfig[i].label);
        labelLength = strlen(severityConfig[i].label);
        if (labelLength < sizeof(buf)) {
            memcpy(buf, severityConfig[i].label, labelLength + 1u);
        } else {
            memcpy(buf, severityConfig[i].label, sizeof(buf) - 1u);
            buf[sizeof(buf) - 1u] = '\0';
        }
        hPtr = Tcl_CreateHashEntry(&severityTable, Ns_StrToLower(buf), &isNew);
        Tcl_SetHashValue(hPtr, INT2PTR(i));
    }
}


/*
 *----------------------------------------------------------------------
 *
 * NsConfigLog --
 *
 *      Config the logging interface.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Depends on configuration file.
 *
 *----------------------------------------------------------------------
 */

void
NsConfigLog(void)
{
    const char *section = NS_GLOBAL_CONFIG_PARAMETERS;

    (void)Ns_LogSeveritySetEnabled(Debug,  Ns_ConfigBool(section, "logdebug",  NS_FALSE));
    (void)Ns_LogSeveritySetEnabled(Dev,    Ns_ConfigBool(section, "logdev",    NS_FALSE));
    (void)Ns_LogSeveritySetEnabled(Notice, Ns_ConfigBool(section, "lognotice", NS_TRUE));

    hostProcPath = ns_strcopy(Ns_ConfigString(section, "loghostproc", NS_EMPTY_STRING));
    Ns_AtomicUint32StoreRelease(&hostProcEnabled, *hostProcPath != '\0' ? 1u : 0u);
    Ns_ThreadSetInitProc(LogThreadInitialize);
    GetCache()->threadTokenLength = 0;
    LogThreadInitialize(NULL);

    {
        bool rollonsignal = NS_TRUE;
#ifdef NS_WITH_DEPRECATED_5_0
        if (Ns_ConfigParameterProvided(section, "logroll")) {
            Ns_LogDeprecatedParameter(section, "logroll", section, "logrollonsignal", NULL);
            rollonsignal = Ns_ConfigBool(section, "logroll", rollonsignal);
        }
#endif
        rollonsignal = Ns_ConfigBool(section, "logrollonsignal", rollonsignal);
        if (rollonsignal) {
            flags |= LOG_ROLL;
        }
    }
    if (Ns_ConfigBool(section, "logsec", NS_TRUE) == NS_TRUE) {
        flags |= LOG_SEC;
    }
    if (Ns_ConfigBool(section, "logusec", NS_FALSE) == NS_TRUE) {
        flags |= LOG_USEC;
    }
    if (Ns_ConfigBool(section, "logusecdiff", NS_FALSE) == NS_TRUE) {
        flags |= LOG_USEC_DIFF;
    }
    if (Ns_ConfigBool(section, "logexpanded", NS_FALSE) == NS_TRUE) {
        flags |= LOG_EXPAND;
    }
    if (Ns_ConfigBool(section, "logthread", NS_TRUE) == NS_TRUE) {
        flags |= LOG_THREAD;
    }
    if (Ns_ConfigBool(section, "logrelative", NS_FALSE) == NS_TRUE) {
        flags |= LOG_RELATIVE;
    }
    if (Ns_ConfigBool(section, "logdeduplicate", NS_FALSE) == NS_TRUE) {
        flags |= LOG_DEDUPLICATE;
    }
    if (Ns_ConfigBool(section, "logcolorize", NS_FALSE) == NS_TRUE) {
        flags |= LOG_COLORIZE;
    }
    prefixColor     = Ns_ConfigGetEnum(section, "logprefixcolor", colors, prefixColor);
    prefixIntensity = Ns_ConfigGetEnum(section, "logprefixintensity", intensities, prefixIntensity);

    maxbackup = (TCL_SIZE_T)Ns_ConfigIntRange(section, "logmaxbackup", 10, 0, 999);

#ifdef NS_WITH_DEPRECATED_5_0
    if (Ns_ConfigParameterProvided(section, "serverlog")) {
        Ns_LogDeprecatedParameter(section, "serverlog", section, "systemlog", NULL);
        if (Ns_ConfigGetValue(section, "systemlog") == NULL) {
            /*
             * We have the deprecated parameter, but not the new one.
             * Use the value from the deprecated parameter
             */
            logfileName = Ns_ConfigFilename(section, "serverlog", 9, nsconf.logDir, "nsd.log", NS_FALSE, NS_TRUE);
        }
    }
#endif
    if (logfileName == NULL) {
        logfileName = Ns_ConfigFilename(section, "systemlog", 9, nsconf.logDir, "nsd.log", NS_FALSE, NS_TRUE);
    }

    rollfmt = ns_strcopy(Ns_ConfigString(section, "logrollfmt", NS_EMPTY_STRING));

}


/*
 *----------------------------------------------------------------------
 *
 * Ns_InfoErrorLog --
 *
 *      Returns the filename of the system log file.
 *      FIXME: It should be: Ns_InfoSystemLog or Ns_InfoServerLog
 *
 * Results:
 *      Log filename or NULL if none.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

const char *
Ns_InfoErrorLog(void)
{
    return logfileName;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_CreateLogSeverity --
 *
 *      Create and return a new log severity with the given name,
 *      which will initially be disabled (except for the built-ins).
 *
 * Results:
 *      The severity.
 *
 * Side effects:
 *      Server will exit if max severities exceeded.
 *
 *----------------------------------------------------------------------
 */

Ns_LogSeverity
Ns_CreateLogSeverity(const char *name)
{
    Ns_LogSeverity  severity;
    Tcl_HashEntry  *hPtr;
    int             isNew = 0;

    NS_NONNULL_ASSERT(name != NULL);

    if (severityIdx >= severityMaxCount) {
        Ns_Fatal("max log severities exceeded");
    }
    Ns_MutexLock(&lock);
    hPtr = Tcl_CreateHashEntry(&severityTable, name, &isNew);
    if (isNew != 0) {
        /*
         * Create new severity.
         */
        severity = severityIdx++;
        Tcl_SetHashValue(hPtr, INT2PTR(severity));
        severityConfig[severity].label = Tcl_GetHashKey(&severityTable, hPtr);
        if (severity >= PredefinedLogSeveritiesCount) {
            /*
             * For the lower severities, we have already defaults; initialize
             * just the higher ones.
             */
            Ns_AtomicUint32StoreRelaxed(&severityEnabled[severity], 0u);
            /*
             * Initialize new severity with default colors.
             */
            severityConfig[severity].color     = COLOR_DEFAULT;
            severityConfig[severity].intensity = COLOR_NORMAL;
        }
    } else {
        severity = PTR2INT(Tcl_GetHashValue(hPtr));
    }
    Ns_MutexUnlock(&lock);

    return severity;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_LogSeverityName --
 *
 *      Given a log severity, return a pointer to its name.
 *
 * Results:
 *      The severity name.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

const char *
Ns_LogSeverityName(Ns_LogSeverity severity)
{
    const char *result;

    if (severity < severityMaxCount) {
        result = severityConfig[severity].label;
    } else {
        result = "Unknown";
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * LogSeverityColor --
 *
 *      Given a log severity, set color in terminal
 *
 * Results:
 *      A print string for setting the color in the terminal.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

static char *
LogSeverityColor(char *buffer, Ns_LogSeverity severity)
{
    if (severity < severityMaxCount) {
        snprintf(buffer, COLOR_BUFFER_SIZE, "%s%d;%dm", LOG_COLORSTART,
                severityConfig[severity].intensity,
                severityConfig[severity].color);
    } else {
        snprintf(buffer, COLOR_BUFFER_SIZE, "%s0m", LOG_COLORSTART);
    }
    return buffer;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_LogSeverityEnabled --
 *
 *      Return true if the given severity level is enabled.
 *
 * Results:
 *      Boolean
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

bool
Ns_LogSeverityEnabled(Ns_LogSeverity severity)
{
    bool result;

    if (likely(severity < severityMaxCount)) {
        result = (Ns_AtomicUint32LoadRelaxed(&severityEnabled[severity]) != 0u);
    } else {
        result = NS_TRUE;
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_LogSeveritySetEnabled --
 *
 *      Allow from the C-API switching of enabled state on and off
 *
 * Results:
 *      Previous enabled state.
 *
 * Side effects:
 *      Atomically replace the enabled flag.
 *
 *----------------------------------------------------------------------
 */
bool
Ns_LogSeveritySetEnabled(Ns_LogSeverity severity, bool enabled)
{
    bool result;

    if (likely(severity < severityMaxCount)) {
        result = (Ns_AtomicUint32ExchangeRelaxed(&severityEnabled[severity], enabled ? 1u : 0u) != 0u);
    } else {
        result = NS_FALSE;
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * LogStats --
 *
 *      Return a Tcl list containing the labels and counts for all
 *      severities. Each count is read atomically. The list is not a
 *      simultaneous snapshot of all severities.
 *
 * Results:
 *      Tcl list
 *
 * Side effects:
 *      None
 *
 *----------------------------------------------------------------------
 */
static Tcl_Obj *
LogStats(void)
{
    Ns_LogSeverity s;
    Tcl_Obj *listObj;

    listObj = Tcl_NewListObj(0, NULL);
    for (s = 0; s < severityIdx; s++) {
        (void)Tcl_ListObjAppendElement(NULL, listObj, Tcl_NewStringObj(severityConfig[s].label, TCL_INDEX_NONE));
        (void)Tcl_ListObjAppendElement(NULL, listObj,
                                       Tcl_NewWideIntObj((Tcl_WideInt)Ns_AtomicUint64LoadRelaxed(&severityCounts[s])));
    }
    return listObj;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_Log --
 *
 *      Send a message to the server log.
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
Ns_Log(Ns_LogSeverity severity, const char *fmt, ...)
{
    va_list ap;

    NS_NONNULL_ASSERT(fmt != NULL);

    va_start(ap, fmt);
    Ns_VALog(severity, fmt, ap);
    va_end(ap);
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_VALog --
 *
 *      Add an entry to the log cache if the severity is not suppressed.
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
Ns_VALog(Ns_LogSeverity severity, const char *fmt, va_list apSrc)
{
    LogCache *cachePtr;

    NS_NONNULL_ASSERT(fmt != NULL);

    /*
     * Skip if logging for the selected severity is disabled or if the
     * severity level is out of range.
     */
    if (likely(severity < severityMaxCount) && Ns_LogSeverityEnabled(severity)) {
        size_t    length, offset;
        LogEntry *entryPtr;

        (void)Ns_AtomicUint64FetchAddRelaxed(&severityCounts[severity], 1u);

        /*
         * Append new or reuse log entry record.
         */
        cachePtr = GetCache();
        if (cachePtr->inTclLog) {
            Tcl_DString ds;
            Ns_Time stamp;

            /*
             * Interpreter initialization and Tcl callbacks can log. Avoid
             * reentering the filters or modifying the active log buffer.
             */
            Tcl_DStringInit(&ds);
            Ns_DStringVPrintf(&ds, fmt, apSrc);
            Ns_GetTime(&stamp);
            (void)LogToFile(INT2PTR(STDERR_FILENO), severity, &stamp,
                            ds.string, (size_t)ds.length);
            Tcl_DStringFree(&ds);
            return;
        }
        if (cachePtr->finalizing) {
            Tcl_DString ds;

            ns_fprintf(stderr, "Log cache is already finalized, ignore logging attempt, message:\n");
            Tcl_DStringInit(&ds);
            Ns_DStringVPrintf(&ds, fmt, apSrc);
            ns_fprintf(stderr, "%s", ds.string);
            Tcl_DStringFree(&ds);
            return;
        }
        if (cachePtr->currentEntry != NULL) {
            entryPtr = cachePtr->currentEntry->nextPtr;
        } else {
            entryPtr = cachePtr->firstEntry;
        }
        if (entryPtr == NULL) {
            entryPtr = LogEntryGet(cachePtr);
            entryPtr->nextPtr = NULL;
            if (cachePtr->currentEntry != NULL) {
                cachePtr->currentEntry->nextPtr = entryPtr;
            } else {
                cachePtr->firstEntry = entryPtr;
            }
        }

        cachePtr->currentEntry = entryPtr;
        cachePtr->count++;

        offset = (size_t)cachePtr->buffer.length;
        Ns_DStringVPrintf(&cachePtr->buffer, fmt, apSrc);
        length = (size_t)cachePtr->buffer.length - offset;

        entryPtr->severity = severity;
        entryPtr->offset   = offset;
        entryPtr->length   = length;
        Ns_GetTime(&entryPtr->stamp);

        /*
         * Flush it out if not held or severity is "Fatal"
         */
        if (!cachePtr->hold || severity == Fatal) {
            LogFlush(cachePtr, NULL, -1, NS_TRUE, NS_TRUE);
        }
    }
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_AddLogFilter --
 *
 *      Adds one user-given log filter.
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
Ns_AddLogFilter(Ns_LogFilter *procPtr, void *arg, Ns_FreeProc *freeProc)
{
    LogFilter *filterPtr = ns_calloc(1u, sizeof *filterPtr);

    NS_NONNULL_ASSERT(procPtr != NULL);
    NS_NONNULL_ASSERT(arg != NULL);

    Ns_MutexLock(&lock);

    if (filters != NULL) {
        filters->nextPtr = filterPtr;
        filterPtr->prevPtr = filters;
    } else {
        filterPtr->prevPtr = NULL;
    }

    filterPtr->nextPtr = NULL;
    filters = filterPtr;

    filterPtr->proc = procPtr;
    filterPtr->arg  = arg;
    filterPtr->freeArgProc = freeProc;
    LogFilterUpdateMode();

    Ns_MutexUnlock(&lock);
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_RemoveLogFilter --
 *
 *      Removes user-given log filter.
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
Ns_RemoveLogFilter(Ns_LogFilter *procPtr, void *const arg)
{
    LogFilter *filterPtr, *freePtr = NULL;

    NS_NONNULL_ASSERT(procPtr != NULL);
    NS_NONNULL_ASSERT(arg != NULL);

    Ns_MutexLock(&lock);
    filterPtr = filters;
    while(filterPtr != NULL) {
        if (filterPtr->proc == procPtr && filterPtr->arg == arg) {
            break;
        }
        filterPtr = filterPtr->prevPtr;
    }
    if (filterPtr != NULL) {
        /*
         * Keep retired nodes linked until their last user leaves. This keeps
         * the traversal links of active callbacks valid while unlocked.
         * New traversals skip retired nodes immediately.
         */
        filterPtr->removed = NS_TRUE;
        /* Never wait from a filter or its cleanup callback: callbacks on
         * different threads may otherwise wait for one another forever. */
        if (Ns_TlsGet(&invocationTls) == NULL) {
            /* Keep the node alive until every waiting remover wakes. */
            filterPtr->waiters++;
            while (filterPtr->refcnt > 0) {
                Ns_CondWait(&cond, &lock);
            }
            filterPtr->waiters--;
        }
        if (filterPtr->refcnt == 0 && filterPtr->waiters == 0) {
            LogFilterDetach(filterPtr);
            freePtr = filterPtr;
        }
    }
    Ns_MutexUnlock(&lock);
    if (freePtr != NULL) {
        LogFilterFree(freePtr);
    }
}

/* Called with lock held. Readers of this flag never dereference filters. */
static void
LogFilterUpdateMode(void)
{
    bool onlyDefault = filters != NULL && filters->prevPtr == NULL
        && !filters->removed && filters->proc == LogToFile
        && filters->arg == INT2PTR(STDERR_FILENO) && filters->freeArgProc == NULL;

    Ns_AtomicUint32StoreRelease(&defaultOnly, onlyDefault ? 1u : 0u);
}

/* Called with lock held and no remaining references. */
static void
LogFilterDetach(LogFilter *filterPtr)
{
    assert(filterPtr->removed && filterPtr->refcnt == 0 && filterPtr->waiters == 0);

    if (filterPtr->prevPtr != NULL) {
        filterPtr->prevPtr->nextPtr = filterPtr->nextPtr;
    }
    if (filterPtr->nextPtr != NULL) {
        filterPtr->nextPtr->prevPtr = filterPtr->prevPtr;
    } else {
        filters = filterPtr->prevPtr;
    }
    filterPtr->prevPtr = NULL;
    filterPtr->nextPtr = NULL;
    LogFilterUpdateMode();
}

/* Detached and exclusively owned: never call user cleanup locked. */
static void
LogFilterFree(LogFilter *filterPtr)
{
    LogInvocation invocation;

    invocation.filterPtr = filterPtr;
    invocation.prevPtr = Ns_TlsGet(&invocationTls);
    Ns_TlsSet(&invocationTls, &invocation);
    if (filterPtr->freeArgProc != NULL && filterPtr->arg != NULL) {
        (*filterPtr->freeArgProc)(filterPtr->arg);
    }
    Ns_TlsSet(&invocationTls, invocation.prevPtr);
    ns_free(filterPtr);
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_Fatal, Panic --
 *
 *      Send a message to the server log with severity level Fatal,
 *      and then exit the nsd process cleanly or abort.
 *
 * Results:
 *      None; does not return.
 *
 * Side effects:
 *      The process will exit or enter the debugger.
 *
 *----------------------------------------------------------------------
 */

void
Ns_Fatal(const char *fmt, ...)
{
    va_list ap;

    NS_NONNULL_ASSERT(fmt != NULL);

    va_start(ap, fmt);
    Ns_VALog(Fatal, fmt, ap);
    va_end(ap);

    if (nsconf.state.pipefd[1] != 0) {
        /*
         * Tell the parent process, that something went wrong.
         */
        if (ns_write(nsconf.state.pipefd[1], "F", 1) < 1) {
            /*
             * In case, the write did not work, do nothing. Ignoring
             * the result can lead to warnings due to
             * warn_unused_result.
             */
            ;
        }
    }

    _exit(1);
}

static void
Panic(const char *fmt, ...)
{
    va_list ap;
    static volatile sig_atomic_t inPanic = 0;

    if (inPanic) {
        ssize_t ignored;
        const char msg[] = "Fatal: recursive panic\n";

        ignored = write(STDERR_FILENO, msg, sizeof(msg) - 1);
        (void)(ignored);
        _exit(1);
    }
    inPanic = 1;

    va_start(ap, fmt);
    Ns_VALog(Fatal, fmt, ap);
    va_end(ap);

    abort();
}



/*
 *----------------------------------------------------------------------
 *
 * Ns_LogTime2, Ns_LogTime --
 *
 *      Copy a local or GMT date and time string useful for common log
 *      format enties (e.g., nslog).
 *
 * Results:
 *      Pointer to given buffer.
 *
 * Side effects:
 *      Will put data into timeBuf, which must be at least 41 bytes
 *      long.
 *
 *----------------------------------------------------------------------
 */

char *
Ns_LogTime(char *timeBuf)
{
    NS_NONNULL_ASSERT(timeBuf != NULL);

    return Ns_LogTime2(timeBuf, NS_TRUE);
}

char *
Ns_LogTime2(char *timeBuf, bool gmt)
{
    Ns_Time now;
    LogCache   *cachePtr = GetCache();
    const char *timeString;
    size_t      timeStringLength;

    NS_NONNULL_ASSERT(timeBuf != NULL);

    if (cachePtr->finalizing) {
        timeBuf[0] = 0;
        return timeBuf;
    }

    /*
     * Add the log stamp
     */
    Ns_GetTime(&now);
    timeString = LogTime(cachePtr, &now, gmt);
    timeStringLength = gmt ? cachePtr->gbufSize : cachePtr->lbufSize;

    assert(timeStringLength < 41);
    assert(timeStringLength == strlen(timeString));

    return memcpy(timeBuf, timeString, timeStringLength + 1u);
}


/*
 *----------------------------------------------------------------------
 *
 * LogTime --
 *
 *      Returns formatted local or gmt time from per-thread cache
 *
 * Results:
 *      Pointer to per-thread buffer.
 *
 * Side effects:
 *      The per-thread cache is updated with second resolution.
 *
 *----------------------------------------------------------------------
 */

static char *
LogTime(LogCache *cachePtr, const Ns_Time *timePtr, bool gmt)
{
    time_t    *tp;
    char      *bp;
    size_t    *sizePtr;

    NS_NONNULL_ASSERT(cachePtr != NULL);
    NS_NONNULL_ASSERT(timePtr != NULL);

    /*
     * Use either GMT or local time.
     */
    if (gmt) {
        tp = &cachePtr->gtime;
        bp = cachePtr->gbuf;
        sizePtr = &cachePtr->gbufSize;
    } else {
        tp = &cachePtr->ltime;
        bp = cachePtr->lbuf;
        sizePtr = &cachePtr->lbufSize;
    }

    /*
     * LogTime has a granularity of seconds. For frequent updates the
     * print string is therefore cached. Check if the value for
     * seconds in the cache is the same as the required value. If not,
     * recompute the string and store it in the cache.
     */
    if (*tp != timePtr->sec) {
        size_t           n;
        time_t           secs;
        const struct tm *ptm;

        *tp = timePtr->sec;

        secs = timePtr->sec;
        ptm = ns_localtime(&secs);

        n = strftime(bp, 32u, "[%d/%b/%Y:%H:%M:%S", ptm);
        if (!gmt) {
            bp[n++] = ']';
            bp[n] = '\0';
        } else {
            long gmtoff;
            char sign;
#ifdef HAVE_TM_GMTOFF
            gmtoff = ptm->tm_gmtoff / 60;
#else
            gmtoff = -1 * (int)timezone / 60;
            if (daylight != 0 && ptm->tm_isdst != 0) {
                gmtoff += 60;
            }
#endif
            if (gmtoff < 0) {
                sign = '-';
                gmtoff *= -1;
            } else {
                sign = '+';
            }
            n += (size_t)snprintf(bp + n, TIME_BUFFER_SIZE - n, " %c%02ld%02ld]",
                                  sign, gmtoff/60, gmtoff%60);
        }
        *sizePtr = n;
    }

    return bp;
}


/*
 *----------------------------------------------------------------------
 *
 * NsTclLogObjCmd --
 *
 *      Implements "ns_log".
 *
 * Results:
 *      Tcl result.
 *
 * Side effects:
 *      See docs.
 *
 *----------------------------------------------------------------------
 */

int
NsTclLogObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    void *addrPtr;
    int   result = TCL_OK;

    if (objc < 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "/severity/ /message .../");
        result = TCL_ERROR;
    } else if (unlikely(GetSeverityFromObj(interp, objv[1], &addrPtr) != TCL_OK)) {
        result = TCL_ERROR;
    } else {
        Ns_LogSeverity severity = PTR2INT(addrPtr);
        Tcl_DString    ds;

        if (likely(objc == 3)) {
            Ns_Log(severity, "%s", Tcl_GetString(objv[2]));
        } else {
            TCL_SIZE_T i;

            Tcl_DStringInit(&ds);
            for (i = 2; i < objc; ++i) {
                Ns_DStringVarAppend(&ds, Tcl_GetString(objv[i]),
                                    i < (objc-1) ? " " : NS_SENTINEL, NS_SENTINEL);
            }
            Ns_Log(severity, "%s", ds.string);
            Tcl_DStringFree(&ds);
        }
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * LogCtlSeverityObjCmd --
 *
 *      Implements "ns_logctl severtiy" command.
 *
 * Results:
 *      Tcl result.
 *
 * Side effects:
 *      See docs.
 *
 *----------------------------------------------------------------------
 */

static int
LogCtlSeverityObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    Ns_LogSeverity    severity = 0; /* default value for the error cases */
    void             *addrPtr = NULL;
    int               result = TCL_OK, color = -1, intensity = -1, givenEnabled = -1;
    Ns_ObjvSpec       lopts[] = {
        {"-color",     Ns_ObjvIndex,  &color,     colors},
        {"-intensity", Ns_ObjvIndex,  &intensity, intensities},
        {"--",         Ns_ObjvBreak,  NULL,       NULL},
        {NULL, NULL, NULL, NULL}
    };
    Ns_ObjvSpec       args[] = {
        {"?enabled",   Ns_ObjvBool,   &givenEnabled, INT2PTR(NS_FALSE)},
        {NULL, NULL, NULL, NULL}
    };

    if (likely(objc < 3)) {
        Tcl_DString  ds, *dsPtr = &ds;

        Tcl_DStringInit(dsPtr);
        Tcl_DStringAppend(dsPtr, "/severity/ ?-color ", TCL_INDEX_NONE);
        Ns_ObjvTablePrint(dsPtr, colors);
        Tcl_DStringAppend(&ds, "? ?-intensity ", TCL_INDEX_NONE);
        Ns_ObjvTablePrint(dsPtr, intensities);
        Tcl_DStringAppend(&ds, "? ?true|false?", TCL_INDEX_NONE);

        Tcl_WrongNumArgs(interp, 2, objv, ds.string);
        Tcl_DStringFree(dsPtr);
        result = TCL_ERROR;

    } else if (GetSeverityFromObj(interp, objv[2], &addrPtr) == TCL_OK) {
        /*
         * Severity lookup was ok
         */
        severity = PTR2INT(addrPtr);

    } else if (objc > 3) {
        /*
         * Severity lookup failed, but more arguments are specified,
         * we create a new severity.
         */
        severity = Ns_CreateLogSeverity(Tcl_GetString(objv[2]));
        assert(severity < severityMaxCount);

    } else {
        /*
         * Probably a typo when querying the severity.
         */
        result = TCL_ERROR;
    }

    if (likely(result == TCL_OK)
        && Ns_ParseObjv(lopts, args, interp, 2, objc-1, objv+1) != NS_OK
        ) {
        result = TCL_ERROR;
    }

    if (likely(result == TCL_OK)) {
        bool enabled;

        assert(severity < severityMaxCount);

        /*
         * Don't allow one to deactivate Fatal.
         */
        if (givenEnabled != -1 && severity != Fatal) {
            enabled = Ns_LogSeveritySetEnabled(severity, givenEnabled == 1);
        } else {
            enabled = Ns_LogSeverityEnabled(severity);
        }

        /*
         * Set color attributes, when available.
         */
        if (color != -1) {
            severityConfig[severity].color = (LogColor)color;
        }
        if (intensity != -1) {
            severityConfig[severity].intensity = (LogColorIntensity)intensity;
        }

        /*
         * Return the previous state on update, or the current state on query.
         */
        Tcl_SetObjResult(interp, Tcl_NewBooleanObj(enabled));
    }

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * StripColorCodes --
 *
 *      Strip ANSI color codes from the specified string.
 *
 * Results:
 *      Stripped string
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static char *
StripColorCodes(char *line, ssize_t len, TCL_SIZE_T *resultLen)
{
    /*
     * Sample color codes:
     *
     *  1b5b303b33326d ; ESC [ 0 ; 3 2 m
     *  1b5b303b33396d ; ESC [ 0 ; 3 9 m
     *  1b5b306d       ; ESC [ 0 m
     *  1b5b313b33316d ; ESC [ 1 ; 3 1 m
     *  1b5b313b33396d ; ESC [ 1 ; 3 9 m
     */
    char *startEsc;
    *resultLen = (TCL_SIZE_T)len;

    startEsc = strchr(line, 27);
    while (startEsc != NULL && *(startEsc + 1) == INTCHAR('[')) {
        const char *p;
        /*
         * In escape mode, strip everything up to the next 'm';
         */
        p = strchr(startEsc + 2, INTCHAR('m'));
        if (p == NULL) {
            /*
             * False alarm (it looked like an escape code, but it is
             * apparently none). Continue after this.
             */
            startEsc += 2;
        } else {
            ptrdiff_t skip = p - startEsc;

            memcpy(startEsc, p+1, (size_t)(*resultLen - (p-line)));
            *resultLen = *resultLen - (TCL_SIZE_T)(skip+1);
        }
        startEsc = strchr(startEsc, 27);
    }

    return line;
}


/*
 *----------------------------------------------------------------------
 *
 * LogCtlGrepObjCmd --
 *
 *      Read the logfile line by line, clean it from color codes,
 *      concatenate continuation lines and grep for content.
 *      Implements "ns_logctl grep" command.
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
LogCtlGrepObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int          result = TCL_OK;
    const char  *string, *filename = logfileName;
    Ns_ObjvSpec  lopts[] = {
        {"-filename", Ns_ObjvString, &filename, NULL},
        {"--",        Ns_ObjvBreak,  NULL,      NULL},
        {NULL, NULL, NULL, NULL}
    };
    Ns_ObjvSpec  largs[] = {
        {"string", Ns_ObjvString, &string, NULL},
        {NULL, NULL, NULL, NULL}
    };

    if (Ns_ParseObjv(lopts, largs, interp, 2, objc, objv) != NS_OK) {
        result = TCL_ERROR;

    } else {
        FILE *file;

        /*
         * Open the file in read mode
         */
        file = fopen(filename, "r");

        if (file == NULL) {
            Ns_TclPrintfResult(interp, "Unable to open the file '%s'", filename);
            result = TCL_ERROR;
        } else {
            TCL_SIZE_T  strippedLen;
            char       *line = NULL, *strippedLine;
            Tcl_DString resultDs, fullLineDs;

            Tcl_DStringInit(&resultDs);
            Tcl_DStringInit(&fullLineDs);

            /*
             * Read the file line by line.
             */
            while (1) {
                size_t  len = 0;
                ssize_t read;

                read = ns_getline(&line, &len, file);
                if (read == -1) {
                    break;
                }

                if (fullLineDs.length != 0) {
                    /*
                     * fullLineDs had already content, append to it.
                     */
                    if (*line != ':') {
                        /*
                         * If the read line starts with a character
                         * different to a colon, it is not a
                         * continuation line, concatenation is done
                         * and we can grep full line.
                         */
                        if (*string != '\0' && strstr(fullLineDs.string, string) != NULL) {
                            strippedLine = StripColorCodes(fullLineDs.string, fullLineDs.length,
                                                           &strippedLen);
                            Tcl_DStringAppend(&resultDs, strippedLine, strippedLen);
                        }
                        Tcl_DStringSetLength(&fullLineDs, 0);
                    }
                }
                /*
                 * Always append the read line to full line.
                 */
                Tcl_DStringAppend(&fullLineDs, line, (TCL_SIZE_T)read);
            }
            if (fullLineDs.length != 0) {
                if (*string != '\0' && strstr(fullLineDs.string, string) != NULL) {
                    strippedLine = StripColorCodes(fullLineDs.string, fullLineDs.length,
                                                   &strippedLen);
                    Tcl_DStringAppend(&resultDs, strippedLine, strippedLen);
                }
            }

            /*
             * Final cleanup.
             */
            fclose(file);
            if (line != NULL) {
                free(line);
            }
            Tcl_DStringFree(&fullLineDs);
            Tcl_DStringResult(interp, &resultDs);
        }
    }
    return result;
}



/*
 *----------------------------------------------------------------------
 *
 * NsTclLogCtlObjCmd --
 *
 *      Implements "ns_logctl". This command provides control over the
 *      the activated severities or buffering of log messages.
 *
 * Results:
 *      Tcl result.
 *
 * Side effects:
 *      See docs.
 *
 *----------------------------------------------------------------------
 */

int
NsTclLogCtlObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int             result = TCL_OK, opt;
    Tcl_DString     ds;
    LogCache       *cachePtr = GetCache();
    LogFilter       filter, *filterPtr = &filter;
    void           *addr;
    Ns_TclCallback *cbPtr;

    static const char *const opts[] = {
        "count",
        "flush",
        "get",
        "grep",
        "hold",
        "peek",
        "register",
        "release",
        "severities",
        "severity",
        "stats",
        "truncate",
        "unregister",
        NULL
    };
    enum {
        CCountIdx,
        CFlushIdx,
        CGetIdx,
        CGrepIdx,
        CHoldIdx,
        CPeekIdx,
        CRegisterIdx,
        CReleaseIdx,
        CSeveritiesIdx,
        CSeverityIdx,
        CStatsIdx,
        CTruncIdx,
        CUnregisterIdx
    };

    if (objc < 2) {
        Tcl_WrongNumArgs(interp, 1, objv, "/subcommand/ ?/arg/?");
        result = TCL_ERROR;

    } else if (Tcl_GetIndexFromObj(interp, objv[1], opts, "subcommand", 0,
                            &opt) != TCL_OK) {
        result = TCL_ERROR;

    } else if (cachePtr->finalizing) {
        /*
         * Silent Ignore.
         */
        result = TCL_OK;

    } else {
        switch (opt) {

        case CRegisterIdx:
            if (objc < 3) {
                Tcl_WrongNumArgs(interp, 2, objv, "/script/ ?/arg .../?");
                result = TCL_ERROR;
            } else {
                cbPtr = Ns_TclNewCallback(interp, (ns_funcptr_t)Ns_TclCallbackProc,
                                          objv[2], (TCL_SIZE_T)(objc - 3), objv + 3);
                Ns_AddLogFilter(LogToTcl, cbPtr, Ns_TclFreeCallback);
                Ns_TclSetAddrObj(Tcl_GetObjResult(interp), filterType, cbPtr);
            }
            break;

        case CUnregisterIdx:
            if (objc != 3) {
                Tcl_WrongNumArgs(interp, 2, objv, "/handle/");
                result = TCL_ERROR;
            } else if (Ns_TclGetAddrFromObj(interp, objv[2], filterType, &addr) != TCL_OK) {
                result = TCL_ERROR;
            } else {
                cbPtr = addr;
                Ns_RemoveLogFilter(LogToTcl, cbPtr);
            }
            break;

        case CHoldIdx:
            if (objc > 2) {
                Tcl_WrongNumArgs(interp, 2, objv, NULL);
                result = TCL_ERROR;
            } else {
                cachePtr->hold = NS_TRUE;
            }
            break;

        case CPeekIdx: NS_FALL_THROUGH; /* fall through */
        case CGetIdx:
            if (objc > 2) {
                Tcl_WrongNumArgs(interp, 2, objv, NULL);
                result = TCL_ERROR;
            } else {
                memset(filterPtr, 0, sizeof(*filterPtr));
                filterPtr->proc = LogToDString;
                filterPtr->arg  = &ds;
                Tcl_DStringInit(&ds);
                LogFlush(cachePtr, filterPtr, -1, (opt == CGetIdx), NS_FALSE);
                Tcl_DStringResult(interp, &ds);
            }
            break;

        case CReleaseIdx:
            cachePtr->hold = NS_FALSE;
            NS_FALL_THROUGH; /* fall through */
        case CFlushIdx:
            if (objc > 2) {
                Tcl_WrongNumArgs(interp, 2, objv, NULL);
                result = TCL_ERROR;
            } else {
                LogFlush(cachePtr, NULL, -1, NS_TRUE, NS_TRUE);
            }
            break;

        case CCountIdx:
            if (objc > 2) {
                Tcl_WrongNumArgs(interp, 2, objv, NULL);
                result = TCL_ERROR;
            } else {
                Tcl_SetObjResult(interp, Tcl_NewIntObj(cachePtr->count));
            }
            break;

        case CTruncIdx: {
            int count = 0;
            Ns_ObjvValueRange countRange = {0, INT_MAX};
            Ns_ObjvSpec       args[] = {
                {"?count", Ns_ObjvInt, &count, &countRange},
                {NULL, NULL, NULL, NULL}
            };
            if (Ns_ParseObjv(NULL, args, interp, 2, objc, objv) != NS_OK) {
                result = TCL_ERROR;
            } else {
                memset(filterPtr, 0, sizeof(*filterPtr));
                LogFlush(cachePtr, filterPtr, count, NS_TRUE, NS_TRUE);
            }
            break;
        }

        case CGrepIdx:
            result = LogCtlGrepObjCmd(clientData, interp, objc, objv);
            break;

        case CSeverityIdx:
            result = LogCtlSeverityObjCmd(clientData, interp, objc, objv);
            break;

        case CSeveritiesIdx:
            if (objc > 2) {
                Tcl_WrongNumArgs(interp, 2, objv, NULL);
                result = TCL_ERROR;
            } else {
                /*
                 * Return all registered severities in a list
                 */
                Tcl_Obj *objPtr = Tcl_GetObjResult(interp);

                for (int i = 0; i < severityIdx; i++) {
                    if (Tcl_ListObjAppendElement(interp, objPtr,
                                                 Tcl_NewStringObj(severityConfig[i].label, TCL_INDEX_NONE))
                        != TCL_OK) {
                        result = TCL_ERROR;
                        break;
                    }
                }
            }
            break;

        case CStatsIdx:
            if (objc > 2) {
                Tcl_WrongNumArgs(interp, 2, objv, NULL);
                result = TCL_ERROR;
            } else {
                Tcl_SetObjResult(interp, LogStats());
            }
            break;

        default:
            /*
             * Unexpected value, raise an exception in development mode.
             */
            assert(opt && 0);
            break;
        }
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * NsTclLogRollObjCmd --
 *
 *      Implements "ns_logroll".
 *
 * Results:
 *      Tcl result.
 *
 * Side effects:
 *      See docs.
 *
 *----------------------------------------------------------------------
 */

int
NsTclLogRollObjCmd(ClientData UNUSED(clientData), Tcl_Interp *interp,
                   TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    int result = TCL_OK;

    if (objc > 1) {
        Tcl_WrongNumArgs(interp, 1, objv, NULL);
        result = TCL_ERROR;
    } else {
        if (Ns_LogRoll() != NS_OK) {
            Ns_TclPrintfResult(interp, "could not roll server log");
        }
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_LogRoll --
 *
 *      Function and signal handler for SIGHUP which will roll the
 *      system log (e.g. "nsd.log". When NaviServer is logging to
 *      stderr (when e.g. started with -f) no rolling will be
 *      performed. The function returns potential errors from
 *      opening the file named by logfileName as result.
 *
 * Results:
 *      NS_OK/NS_ERROR
 *
 * Side effects:
 *      Will rename the log file and reopen it.
 *
 *----------------------------------------------------------------------
 */

Ns_ReturnCode
Ns_LogRoll(void)
{
    Ns_ReturnCode status;

    Ns_Log(Notice, "Ns_LogRoll called, logfileName '%s' logOpenCalled %d",
           (logfileName != NULL) ? logfileName : "NULL", logOpenCalled);

    if (logfileName != NULL && logOpenCalled) {
        status = Ns_RollFileCondFmt(LogOpen, LogClose, NULL,
                                    logfileName, rollfmt, maxbackup);
    } else {
        status = NS_OK;
    }

    return status;
}



/*
 *----------------------------------------------------------------------
 *
 * NsLogOpen --
 *
 *      Open the log file. Adjust configurable parameters, too.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Configures this module to use the newly opened log file.  If
 *      LogRoll is turned on in the configuration file, then it registers a
 *      signal callback.
 *
 *----------------------------------------------------------------------
 */

void
NsLogOpen(void)
{
    /*
     * Open the log and register the signal roll.
     */

    if (LogOpen(NULL) != NS_OK) {
        int ecode = logfileName != NULL ? errno : ENOENT;

        Ns_Fatal("log: failed to open system log file '%s': '%s'",
                 logfileName != NULL ? logfileName : "NULL", strerror(ecode));
    }
    if ((flags & LOG_ROLL) != 0u) {
        Ns_Callback *proc = (Ns_Callback *)(ns_funcptr_t)Ns_LogRoll;
        (void) Ns_RegisterAtSignal(proc, NULL);
    }
    logOpenCalled = NS_TRUE;
}


/*
 *----------------------------------------------------------------------
 *
 * LogOpen --
 *
 *      Open the log filename specified in the global variable
 *      'logfileName'. If it is successfully opened, make that file the
 *      sink for stdout and stderr too.
 *
 * Results:
 *      NS_OK/NS_ERROR.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
LogOpen(void *UNUSED(arg))
{
    int           fd;
    Ns_ReturnCode status = NS_OK;
    unsigned int  oflags;

    oflags = O_WRONLY | O_APPEND | O_CREAT;

#ifdef O_LARGEFILE
    oflags |= O_LARGEFILE;
#endif

    if (logfileName == NULL) {
        Ns_Log(Error, "log: undefined system log file");
        status = NS_ERROR;

    } else {
        fd = ns_open(logfileName, (int)oflags, 0644);
        if (fd == NS_INVALID_FD) {
            Ns_Log(Error, "log: failed to open system log file '%s': '%s'",
                   logfileName, strerror(errno));
            status = NS_ERROR;

        } else {
            /*
             * Route stderr to the file.  If ns_open() returned STDERR_FILENO,
             * dup2() is effectively a no-op; otherwise STDERR_FILENO receives
             * a duplicate of fd.
             */
            if (ns_dup2(fd, STDERR_FILENO) == -1) {
                Ns_Log(Error, "log: failed to route stderr to file '%s': '%s'",
                       logfileName, strerror(errno));
                status = NS_ERROR;
            }

            /*
             * Once stderr has been routed successfully, the original descriptor
             * is no longer needed unless it is stderr itself.  In the special
             * case where ns_open() returned STDOUT_FILENO, closing it here is
             * fine: stdout will be recreated from stderr below.
             */
            if (status == NS_OK && fd != STDERR_FILENO) {
                (void) ns_close(fd);
                fd = NS_INVALID_FD;
            }

            /*
             * Route stdout to the same file as stderr.
             */
            if (status == NS_OK && ns_dup2(STDERR_FILENO, STDOUT_FILENO) == -1) {
                Ns_Log(Error, "log: failed to route stdout to file: '%s'",
                       strerror(errno));
                status = NS_ERROR;
            }

            /*
             * If routing stderr failed, fd still belongs to this function and
             * must be closed unless it is one of the standard descriptors.
             */
            if (status != NS_OK && fd != NS_INVALID_FD
                && fd != STDERR_FILENO && fd != STDOUT_FILENO) {
                (void) ns_close(fd);
            }

            if (status == NS_OK) {
                Ns_Log(Notice, "log: continue system log via file: %s", logfileName);
            }
        }
    }

    return status;
}


/*
 *----------------------------------------------------------------------
 *
 * LogFlush --
 *
 *      Flush per-thread log cache, optionally truncating the
 *      cache to some given count of log entries.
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
LogFlush(LogCache *cachePtr, LogFilter *listPtr, int count, bool trunc, bool locked)
{
    int            nentry = 0;
    LogFilter     *cPtr, *freeList = NULL, fallback;
    LogEntry      *ePtr;

    NS_NONNULL_ASSERT(cachePtr != NULL);
    assert(locked || listPtr != NULL);

    /*
     * The built-in sink has constant arguments and no user cleanup. When it
     * is the sole filter, use a private descriptor instead of reading the
     * registry or taking references. A registration concurrent with this
     * load takes effect on a subsequent flush, as with a captured filter head.
     * Custom filters always use the synchronized traversal below.
     */
    if (locked && listPtr == NULL
        && Ns_AtomicUint32LoadAcquire(&defaultOnly) != 0u) {
        memset(&fallback, 0, sizeof(fallback));
        fallback.proc = LogToFile;
        fallback.arg = INT2PTR(STDERR_FILENO);
        listPtr = &fallback;
        locked = NS_FALSE;
    }

    /*fprintf(stderr, "#### %s cachePtr %p locked %d count %d cachePtr->count %d hold %d\n",
      Ns_ThreadGetName(), (void*)cachePtr, locked, count, cachePtr->count, cachePtr->hold);*/

    if (locked) {
        Ns_MutexLock(&lock);
    }

    ePtr = cachePtr->firstEntry;
    while (ePtr != NULL && cachePtr->currentEntry != NULL) {
        const char *logString = cachePtr->buffer.string + ePtr->offset;

        /* Select the current head only while holding the registry lock. */
        cPtr = (listPtr != NULL) ? listPtr : filters;
        while (cPtr != NULL) {
            LogFilter *nextPtr;

            if (cPtr->proc != NULL && !cPtr->removed) {
                Ns_ReturnCode status;
                LogInvocation invocation;

                if (locked) {
                    cPtr->refcnt++;
                    invocation.filterPtr = cPtr;
                    invocation.prevPtr = Ns_TlsGet(&invocationTls);
                    Ns_TlsSet(&invocationTls, &invocation);
                    Ns_MutexUnlock(&lock);
                }
                status = (*cPtr->proc)(cPtr->arg, ePtr->severity,
                                       &ePtr->stamp, logString, ePtr->length);
                if (locked) {
                    Ns_MutexLock(&lock);
                    Ns_TlsSet(&invocationTls, invocation.prevPtr);
                    cPtr->refcnt--;
                    Ns_CondBroadcast(&cond);
                }
                nextPtr = cPtr->prevPtr;
                if (locked && cPtr->removed
                    && cPtr->refcnt == 0 && cPtr->waiters == 0) {
                    LogFilterDetach(cPtr);
                    cPtr->nextPtr = freeList;
                    freeList = cPtr;
                }
                if (status == NS_ERROR) {
                    /* Ensure an entry rejected by a filter reaches a sink. */
                    (void) LogToFile(INT2PTR(STDERR_FILENO), ePtr->severity,
                                     &ePtr->stamp, logString, ePtr->length);
                    break;
                }
            } else {
                nextPtr = cPtr->prevPtr;
            }
            cPtr = nextPtr;
        }

        nentry++;
        if ((count > 0 && nentry >= count) || ePtr == cachePtr->currentEntry) {
            break;
        }
        ePtr = ePtr->nextPtr;
    }

    if (trunc) {
        if (count > 0) {
            size_t length = (ePtr != NULL) ? (ePtr->offset + ePtr->length) : 0u;
            cachePtr->count = (length != 0u) ? nentry : 0;
            cachePtr->currentEntry = ePtr;
            Tcl_DStringSetLength(&cachePtr->buffer, (TCL_SIZE_T)length);
        } else {
            LogEntry *entryPtr, *tmpPtr;

            /*
             * The cache is reset (count <= 0). If there are log
             * entries in the cache, first zero the pointers
             * to minimize free memory reads probability when
             * no locks are applied, then flush the memory.
             */
            entryPtr = cachePtr->firstEntry;

            cachePtr->count = 0;
            cachePtr->currentEntry = NULL;
            cachePtr->firstEntry = NULL;
            Tcl_DStringSetLength(&cachePtr->buffer, 0);

            for (; entryPtr != NULL; entryPtr = tmpPtr) {
                tmpPtr = entryPtr->nextPtr;
                LogEntryFree(cachePtr, entryPtr);
            }
        }
    }

    if (locked) {
        Ns_MutexUnlock(&lock);
    }

    /* No traversal pointer or cache entry is live across user cleanup. */
    while (freeList != NULL) {
        LogFilter *freePtr = freeList;

        freeList = freePtr->nextPtr;
        LogFilterFree(freePtr);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * LogClose --
 *
 *      Close the logfile. Since unixes, this happens via stderr
 *      magic, we need here just the handling for windows.
 *
 * Results:
 *      NS_OK
 *
 * Side effects:
 *      Closing the STDERR+STDOUT on windows.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
LogClose(void *UNUSED(arg))
{
    /*
     * Probably, LogFlush() should be done here as well, but it was
     * not used so far at this place.
     */
#ifdef _WIN32
    /* On Windows you MUST close stdout and stderr now, or
       Tcl_FSRenameFile() will fail with "Permission denied". */
    (void)ns_close(STDOUT_FILENO);
    (void)ns_close(STDERR_FILENO);
#endif
    return NS_OK;
}



/*
 *----------------------------------------------------------------------
 *
 * LogToDString --
 *
 *      Callback to write the log line to the passed dynamic string.
 *
 * Results:
 *      Standard NS result code.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

static Ns_ReturnCode
LogToDString(void *arg, Ns_LogSeverity severity, const Ns_Time *stamp,
             const char *msg, size_t len)
{
    Tcl_DString   *dsPtr  = arg;
    LogCache      *cachePtr = GetCache();
    char           buffer[COLOR_BUFFER_SIZE];
    static Ns_Time startTime = {0};
    Ns_Time        usedTime;

    NS_NONNULL_ASSERT(arg != NULL);
    NS_NONNULL_ASSERT(stamp != NULL);
    NS_NONNULL_ASSERT(msg != NULL);

    if (cachePtr->finalizing) {
        /*
         * Silent fail.
         */
        return NS_OK;
    }

    if ((flags & LOG_RELATIVE) != 0u) {
        if (startTime.sec == 0) {
            Ns_GetTime(&startTime);
        }
        Ns_DiffTime(stamp, &startTime, &usedTime);
        stamp = &usedTime;
        Ns_DStringPrintf(dsPtr, "[" NS_TIME_T_FMT "]", NS_TIME_T_ARG(stamp->sec));
    }

    /*
     * In case colorization was configured, add the necessary escape
     * sequences.
     */
    if ((flags & LOG_COLORIZE) != 0u) {
        Ns_DStringPrintf(dsPtr, "%s%d;%dm", LOG_COLORSTART, prefixIntensity, prefixColor);
    }

    if ((flags & LOG_SEC) != 0u && ((flags & LOG_RELATIVE) == 0)) {
        const char *timeString;
        size_t      timeStringLength;

        /*
         * Add the log stamp
         */
        timeString = LogTime(cachePtr, stamp, NS_FALSE);
        timeStringLength = cachePtr->lbufSize;
        Tcl_DStringAppend(dsPtr, timeString, (TCL_SIZE_T)timeStringLength);
    }

    if ((flags & LOG_USEC) != 0u) {
        Tcl_DStringSetLength(dsPtr, dsPtr->length - 1);
        Ns_DStringPrintf(dsPtr, ".%06ld]", stamp->usec);
    }

    if ((flags & LOG_USEC_DIFF) != 0u) {
        Ns_Time        now;
        static Ns_Time last = {0, 0};

        Ns_GetTime(&now);
        /*
         * Initialize if needed.
         */
        if (last.sec == 0) {
            last.sec = now.sec;
            last.usec = now.usec;
        }
        /*
         * Skip last char.
         */
        Tcl_DStringSetLength(dsPtr, dsPtr->length - 1);
        /*
         * Handle change in seconds.
         */
        if (last.sec < now.sec) {
            last.sec = now.sec;
            Ns_DStringPrintf(dsPtr, "-%.6ld]", now.usec + (1000000 - last.usec));
        } else {
            Ns_DStringPrintf(dsPtr, "-%.6ld]", now.usec-last.usec);
        }
        last.usec = now.usec;
    }
    if ((flags & LOG_THREAD) != 0u) {
        Tcl_DStringAppend(dsPtr, cachePtr->threadToken, cachePtr->threadTokenLength);
    }
    if ((flags & LOG_COLORIZE) != 0u) {
        Ns_DStringPrintf(dsPtr, "[%s] %s%s%s: ",
                         Ns_ThreadGetName(),
                         (const char *)LOG_COLOREND,
                         LogSeverityColor(buffer, severity),
                         Ns_LogSeverityName(severity));
    } else {
        Ns_DStringPrintf(dsPtr, "[%s] %s: ",
                         Ns_ThreadGetName(),
                         Ns_LogSeverityName(severity));
    }

    if ((flags & LOG_EXPAND) != 0u) {
        Tcl_DStringAppend(dsPtr, "\n    ", 5);
    }

    /*
     * Add the log message
     */
    if (len > 0) {
        if (nsconf.sanitize_logfiles > 0) {
            Ns_DStringAppendPrintable(dsPtr,
                                      nsconf.sanitize_logfiles >= 2,
                                      nsconf.sanitize_logfiles == 3,
                                      msg, len);
        } else {
            Tcl_DStringAppend(dsPtr, msg, (TCL_SIZE_T)len);
        }
    }
    if ((flags & LOG_COLORIZE) != 0u) {
        Tcl_DStringAppend(dsPtr, (const char *)LOG_COLOREND, 4);
    }
    Tcl_DStringAppend(dsPtr, "\n", 1);
    if ((flags & LOG_EXPAND) != 0u) {
        Tcl_DStringAppend(dsPtr, "\n", 1);
    }

    return NS_OK;
}


/*
 *----------------------------------------------------------------------
 *
 * LogToFile --
 *
 *      Callback to write the log line to the passed file descriptor.
 *
 * Results:
 *      Returns always NS_OK
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
LogToFile(void *arg, Ns_LogSeverity severity, const Ns_Time *stamp,
          const char *msg, size_t len)
{
#if defined(NS_THREAD_LOCAL)
    static NS_THREAD_LOCAL size_t sameLineCount = 1u;
    static NS_THREAD_LOCAL size_t lastLen = 0u;
    static NS_THREAD_LOCAL uint64_t lastHash = 0u;
    static NS_THREAD_LOCAL Ns_LogSeverity lastSeverity = 0u;
    int      fd = PTR2INT(arg);
    uint64_t hash = 0u;
    bool     dedup    = ((flags & LOG_DEDUPLICATE) != 0u);
    bool     suppress = false;

    NS_NONNULL_ASSERT(arg != NULL);
    NS_NONNULL_ASSERT(stamp != NULL);
    NS_NONNULL_ASSERT(msg != NULL);

    if (dedup) {
        //hash = NsTclHash(msg);
        hash = rapidhash(msg, len);
        //fprintf(stderr, "LOG compute hash len %lu MSG <%s> hash %llu\n", len, msg, hash);
        if (hash == lastHash && lastLen == len && lastSeverity == severity) {
           /*
             * The last message was the same; just bump the counter
             * and skip logging this one.
             */
            sameLineCount++;
            suppress = true;
            //fprintf(stderr, "LOG suppress len %lu MSG <%s> hash %lu\n", len, msg, NsTclHash(msg));
        }
    }

    if (!suppress) {
        /*
         * Either deduplication is disabled, or this is a different
         * message.  If sameLineCount > 1, add a message telling how
         * often the last message was repeated, before reporting the
         * actual message.
         */
        Tcl_DString ds;

        Tcl_DStringInit(&ds);

        //fprintf(stderr, "LOG len %lu MSG <%s> hash %lu same line count %lu\n", len, msg, hash, sameLineCount);

        if (sameLineCount > 1) {
            Tcl_DString dsRepeat;

            Tcl_DStringInit(&dsRepeat);
            Ns_DStringPrintf(&dsRepeat, "last log entry for this thread was repeated %lu times", sameLineCount);
            (void) LogToDString(&ds, lastSeverity, stamp, dsRepeat.string, (size_t)dsRepeat.length);
            (void) NsAsyncWrite(fd, ds.string, (size_t)ds.length);
            Tcl_DStringFree(&dsRepeat);

            Tcl_DStringSetLength(&ds, 0);
            sameLineCount = 1u;
        }

        (void) LogToDString(&ds, severity, stamp, msg, len);
        (void) NsAsyncWrite(fd, ds.string, (size_t)ds.length);
        Tcl_DStringFree(&ds);

        lastLen = len;
        lastHash = hash; /* 0 when dedup is off, same as before */
        lastSeverity = severity;
    }
#else
    int         fd = PTR2INT(arg);
    Tcl_DString ds;

    NS_NONNULL_ASSERT(arg != NULL);
    NS_NONNULL_ASSERT(stamp != NULL);
    NS_NONNULL_ASSERT(msg != NULL);

    Tcl_DStringInit(&ds);

    (void) LogToDString(&ds, severity, stamp, msg, len);
    (void) NsAsyncWrite(fd, ds.string, (size_t)ds.length);

    Tcl_DStringFree(&ds);
#endif

    return NS_OK;
}


/*
 *----------------------------------------------------------------------
 *
 * LogToTcl --
 *
 *      Callback to pass the log information to Tcl.
 *
 *      This function may return NS_ERROR in which case the
 *      caller should skip invoking other filters.
 *      In such case, a log-entry with the error message is
 *      produced in the default log sink (log file).
 *      For all other cases, caller should continue with the
 *      next registered callback.
 *
 * Results:
 *      Standard NS result code.
 *
 * Side effects:
 *      This call deliberately does not use Ns_TclEvalCallback(), as
 *      if the Tcl code throws error, that one will invoke
 *      Ns_TclLogError() and will deadlock in the log code.
 *
 *----------------------------------------------------------------------
 */

static Ns_ReturnCode
LogToTcl(void *arg, Ns_LogSeverity severity, const Ns_Time *stamp,
         const char *msg, size_t len)
{
    Ns_ReturnCode         status;

    NS_NONNULL_ASSERT(arg != NULL);
    NS_NONNULL_ASSERT(stamp != NULL);
    NS_NONNULL_ASSERT(msg != NULL);

    if (severity == Fatal) {
        /*
         * In case of Fatal severity, do nothing. We have to assume
         * that Tcl is not functioning anymore.
         */
        status = NS_OK;

    } else {
        void                 *logfile = INT2PTR(STDERR_FILENO);
        Tcl_DString           ds, ds2;
        Tcl_Interp           *interp;
        const Ns_TclCallback *cbPtr = (Ns_TclCallback *)arg;
        LogCache            *cachePtr = GetCache();

        cachePtr->inTclLog = NS_TRUE;

        /*
         * Try to obtain an interpreter:
         */
        interp = Ns_TclAllocateInterp(cbPtr->server);
        if (interp == NULL) {
            (void)LogToFile(logfile, Error, stamp,
                            "LogToTcl: can't get interpreter", 31u);
            status = NS_ERROR;
        } else {
            int      ret;
            Tcl_Obj *stampObj = Tcl_NewObj();

            Tcl_DStringInit(&ds);
            Ns_TclSetTimeObj(stampObj, stamp);

            /*
             * Construct args for passing to the callback script:
             *
             *      callback severity timestamp log ?arg...?
             *
             * The script may contain blanks therefore append as regular
             * string instead of as list element.  Other arguments are
             * appended to it as elements.
             */
            Ns_DStringVarAppend(&ds, cbPtr->script, " ", Ns_LogSeverityName(severity), NS_SENTINEL);
            Tcl_DStringAppendElement(&ds, Tcl_GetString(stampObj));
            Tcl_DecrRefCount(stampObj);

            /*
             * Append n bytes of msg as proper list element to ds. Since
             * Tcl_DStringAppendElement has no length parameter, we have
             * to use a temporary DString here.
             */
            Tcl_DStringInit(&ds2);
            Tcl_DStringAppend(&ds2, msg, (TCL_SIZE_T)len);
            Tcl_DStringAppendElement(&ds, ds2.string);
            Tcl_DStringFree(&ds2);

            for (TCL_SIZE_T ii = 0; ii < cbPtr->argc; ii++) {
                Tcl_DStringAppendElement(&ds, cbPtr->argv[ii]);
            }
            ret = Tcl_EvalEx(interp, ds.string, ds.length, 0);
            if (ret == TCL_ERROR) {

                /*
                 * Error in Tcl callback is always logged to file.
                 */
                Tcl_DStringSetLength(&ds, 0);
                Tcl_DStringAppend(&ds, "LogToTcl: ", 10);
                Tcl_DStringAppend(&ds, Tcl_GetStringResult(interp), TCL_INDEX_NONE);
                (void)LogToFile(logfile, Error, stamp, ds.string, (size_t)ds.length);
            }
            Tcl_DStringFree(&ds);
            Ns_TclDeAllocateInterp(interp);

            status = (ret == TCL_ERROR) ? NS_ERROR: NS_OK;
        }
        cachePtr->inTclLog = NS_FALSE;
    }
    return status;
}


/*
 *----------------------------------------------------------------------
 *
 * GetCache --
 *
 *      Get the per-thread LogCache struct.
 *
 * Results:
 *      Pointer to per-thread struct.
 *
 * Side effects:
 *      Memory for struct is allocated on first call.
 *
 *----------------------------------------------------------------------
 */

static LogCache *
GetCache(void)
{
#if defined(NS_THREAD_LOCAL)
    static NS_THREAD_LOCAL LogCache *cachePtr = NULL;

    if (cachePtr == NULL) {
        cachePtr = ns_calloc(1u, sizeof(LogCache));
        Tcl_DStringInit(&cachePtr->buffer);
        Ns_TlsSet(&tls, cachePtr);
        LogThreadInitialize(NULL);
    }
#else
    LogCache *cachePtr;

    cachePtr = Ns_TlsGet(&tls);
    if (cachePtr == NULL) {
        cachePtr = ns_calloc(1u, sizeof(LogCache));
        Tcl_DStringInit(&cachePtr->buffer);
        Ns_TlsSet(&tls, cachePtr);
        LogThreadInitialize(NULL);
    }
#endif
    return cachePtr;
}


/*
 *----------------------------------------------------------------------
 *
 * LogThreadHostIds --
 *
 *      Read the calling thread's identity through an optional host procfs mount.
 *      The first NSpid is relative to that mount's PID namespace. Require its
 *      innermost ID to match our native TID before accepting a mapping.
 *
 * Results:
 *      True with host PID/TID, false for unavailable or invalid information.
 *
 * Side effects:
 *      Disable future attempts after an open/read failure or malformed data.
 *      No directory scans or logging are performed here.
 *
 *----------------------------------------------------------------------
 */

static bool
LogThreadHostIds(const char *path, uint64_t tid, uint64_t *pidPtr,
                uint64_t *tidPtr)
{
    char     filename[PATH_MAX], line[1024];
    FILE    *fp;
    uint64_t hostPid = 0u, hostTid = 0u, lastTid = 0u;
    int      length;
    bool     valid = NS_TRUE;

    length = snprintf(filename, sizeof(filename), "%s/thread-self/status", path);
    fp = length > 0 && (size_t)length < sizeof(filename) ? fopen(filename, "r") : NULL;
    if (fp == NULL) {
        Ns_AtomicUint32StoreRelease(&hostProcEnabled, 0u);
        return NS_FALSE;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        const char *p;
        bool        process;

        process = strncmp(line, "Tgid:", 5u) == 0;
        if (process || strncmp(line, "NSpid:", 6u) == 0) {
            p = line + (process ? 5 : 6);
            while (*p != '\0') {
                char              *end;
                unsigned long long value;

                while (isspace(UCHAR(*p)) != 0) {
                    ++p;
                }
                if (*p == '\0') {
                    break;
                }
                if (isdigit(UCHAR(*p)) == 0) {
                    valid = NS_FALSE;
                    break;
                }
                errno = 0;
                value = strtoull(p, &end, 10);
                if (errno == ERANGE || value == 0u
                    || (*end != '\0' && isspace(UCHAR(*end)) == 0)) {
                    valid = NS_FALSE;
                    break;
                }
                if (process) {
                    hostPid = (uint64_t)value;
                    while (isspace(UCHAR(*end)) != 0) {
                        ++end;
                    }
                    if (*end != '\0') {
                        valid = NS_FALSE;
                    }
                    break;
                }
                if (hostTid == 0u) {
                    hostTid = (uint64_t)value;
                }
                lastTid = (uint64_t)value;
                p = end;
            }
        }
    }
    if (ferror(fp) != 0 || !valid || hostPid == 0u || hostTid == 0u) {
        Ns_AtomicUint32StoreRelease(&hostProcEnabled, 0u);
        valid = NS_FALSE;
    }
    (void)fclose(fp);
    if (valid && lastTid == tid) {
        *pidPtr = hostPid;
        *tidPtr = hostTid;
        return NS_TRUE;
    }
    return NS_FALSE;
}


/*
 *----------------------------------------------------------------------
 *
 * LogThreadInitialize --
 *
 *      Prepare the immutable log token and optional lifetime mapping once in
 *      the owning thread. Native identity discovery precedes formatting, so
 *      registration of external threads can safely invoke this routine again.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Initialize the log cache; optionally read host procfs and log a mapping.
 *      Called outside master/logging locks, never for disabled log messages.
 *
 *----------------------------------------------------------------------
 */

static void
LogThreadInitialize(void *UNUSED(arg))
{
    LogCache *cachePtr = GetCache();
    uint64_t  tid = Ns_ThreadGetOsId();

    if (cachePtr->threadTokenLength == 0) {
        char *tokenPtr = cachePtr->threadToken;

        /* Two uint64 decimal values and delimiters fit in the 64-byte token. */
        *tokenPtr++ = '[';
        tokenPtr += ns_uint64toa(tokenPtr, (uint64_t)Ns_InfoPid());
        *tokenPtr++ = '.';
        if (tid != 0u) {
            tokenPtr += ns_uint64toa(tokenPtr, tid);
        } else {
            tokenPtr += ns_uint64tohex(tokenPtr, (uint64_t)Ns_ThreadId());
        }
        *tokenPtr++ = ']';
        *tokenPtr = '\0';
        cachePtr->threadTokenLength = (TCL_SIZE_T)(tokenPtr - cachePtr->threadToken);
    }
    if (!cachePtr->mappingChecked && tid != 0u
        && Ns_AtomicUint32LoadAcquire(&hostProcEnabled) != 0u) {
        uint64_t hostPid, hostTid;

        /* Mark before logging, which may reenter the thread's log cache. */
        cachePtr->mappingChecked = NS_TRUE;
        if (LogThreadHostIds(hostProcPath, tid, &hostPid, &hostTid)) {
            Ns_Time started;

            Ns_GetTime(&started);
            Ns_Log(Notice, "thread identity: pid=%d tid=%" PRIu64
                   " hostPid=%" PRIu64 " hostTid=%" PRIu64 " nativeThreadLibraryId=%" PRIxPTR
                   " startedAt=%" PRId64 ".%06ld",
                   (int)Ns_InfoPid(), tid, hostPid, hostTid, Ns_ThreadId(),
                   (int64_t)started.sec, started.usec);
        }
    }
}

#if !defined(NS_THREAD_LOCAL)
static void LogEntriesFree(void *arg)
{
    ns_free(arg);
}
#endif

static LogEntry *
LogEntryGet(const LogCache *cachePtr)
{
    LogEntry *entryPtr;

    if (cachePtr->hold) {
        entryPtr = ns_malloc(sizeof(LogEntry));
    } else {
#if defined(NS_THREAD_LOCAL)
        static NS_THREAD_LOCAL LogEntry logEntry = {0};
        entryPtr = &logEntry;
#else
        entryPtr = Ns_TlsGet(&tlsEntry);
        if (entryPtr == NULL) {
            entryPtr = ns_calloc(1u, sizeof(LogEntry));
            Ns_TlsSet(&tlsEntry, entryPtr);
        }
#endif
    }
    return entryPtr;
}

static void
LogEntryFree(const LogCache *cachePtr, LogEntry *logEntryPtr)
{
    if (cachePtr->hold) {
        memset(logEntryPtr, 0, sizeof(LogEntry));
        ns_free(logEntryPtr);
    } else {
        /*
         * The entry remains associated with the current thread and is
         * released by LogEntriesFree() when the thread terminates.
         */
    }
}


/*
 *----------------------------------------------------------------------
 *
 * FreeCache --
 *
 *      TLS cleanup callback to destroy per-thread Cache struct.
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
FreeCache(void *arg)
{
    LogCache *cachePtr = (LogCache *)arg;

    if (!cachePtr->finalizing) {

        cachePtr->finalizing = NS_TRUE;

        LogFlush(cachePtr, NULL, -1, NS_TRUE, NS_TRUE);

        Tcl_DStringFree(&cachePtr->buffer);
        ns_free(cachePtr);
    }
}


/*
 *----------------------------------------------------------------------
 *
 * GetSeverityFromObj --
 *
 *      Get the severity level from the Tcl_Obj, possibly setting
 *      its internal representation.
 *
 * Results:
 *      TCL_OK or TCL_ERROR.
 *
 * Side effects:
 *      Error message left in Tcl interp on error.
 *
 *----------------------------------------------------------------------
 */

static int
GetSeverityFromObj(Tcl_Interp *interp, Tcl_Obj *objPtr, void **addrPtrPtr)
{
    int result = TCL_OK;

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(objPtr != NULL);
    NS_NONNULL_ASSERT(addrPtrPtr != NULL);

    if (Ns_TclGetOpaqueFromObj(objPtr, severityType, addrPtrPtr) != TCL_OK) {
        const Tcl_HashEntry *hPtr;

        Ns_MutexLock(&lock);
        hPtr = Tcl_FindHashEntry(&severityTable, Tcl_GetString(objPtr));
        Ns_MutexUnlock(&lock);

        if (hPtr != NULL) {
            *addrPtrPtr = Tcl_GetHashValue(hPtr);
        } else {
            int i;
            /*
             * Check for a legacy integer severity.
             */
            if (Tcl_GetIntFromObj(NULL, objPtr, &i) == TCL_OK
                && i < severityMaxCount) {
                *addrPtrPtr = INT2PTR(i);
            } else {
                Tcl_DString ds;

                Tcl_DStringInit(&ds);
                Ns_DStringPrintf(&ds, "unknown severity: \"%s\":"
                                 " should be one of: ", Tcl_GetString(objPtr));
                for (i = 0; i < severityIdx; i++) {
                    Tcl_DStringAppend(&ds, severityConfig[i].label, TCL_INDEX_NONE);
                    Tcl_DStringAppend(&ds, " ", 1);
                }
                Tcl_DStringResult(interp, &ds);
                result = TCL_ERROR;
            }
        }
        if (result == TCL_OK) {
            /*
             * Stash the severity for future speedy lookup.
             */
            Ns_TclSetOpaqueObj(objPtr, severityType, *addrPtrPtr);
        }
    }

    return result;
}


#ifdef NS_WITH_DEPRECATED
/*
 *----------------------------------------------------------------------
 *
 * Ns_SetLogFlushProc, Ns_SetNsLogProc --
 *
 *      Deprecated (and disabled) calls.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Will exit the server.
 *
 *----------------------------------------------------------------------
 */

void
Ns_SetLogFlushProc(Ns_LogFlushProc *UNUSED(procPtr))
{
    Ns_Fatal("Ns_SetLogFlushProc: deprecated, use Ns_AddLogFilter() instead");
}

void
Ns_SetNsLogProc(Ns_LogProc *UNUSED(procPtr))
{
    Ns_Fatal("Ns_SetNsLogProc: deprecated, use Ns_AddLogFilter() instead");
}
#endif

/*
 * Local Variables:
 * mode: c
 * c-basic-offset: 4
 * fill-column: 70
 * indent-tabs-mode: nil
 * End:
 */
