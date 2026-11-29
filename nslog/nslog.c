/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * The Initial Developer of the Original Code and related documentation
 * is America Online, Inc. Portions created by AOL are Copyright (C) 1999
 * America Online, Inc. All Rights Reserved.
 */

/*
 * nslog.c --
 *
 *    Implements access logging in the NCSA Common Log format.
 *
 */

#include "ns.h"
#include <ctype.h>  /* isspace */
#include "../nsd/asyncwriter.h"
#include "scan.h"

#define LOG_COMBINED      0x01u
#define LOG_FMTTIME       0x02u
#define LOG_REQTIME       0x04u
#define LOG_PARTIALTIMES  0x08u
#ifdef NS_WITH_DEPRECATED
# define LOG_CHECKFORPROXY 0x10u
#endif
#define LOG_SUPPRESSQUERY 0x20u
#define LOG_THREADNAME    0x40u
#define LOG_MASKIP        0x80u

#if !defined(PIPE_BUF)
# define PIPE_BUF 512
#endif

NS_EXTERN const int Ns_ModuleVersion;
NS_EXPORT const int Ns_ModuleVersion = 1;
static const char *logType = "ACCESSLOG";
static const char *slowLogType = "SLOWACCESSLOG";

typedef struct Log {
    struct Log  *slowLog;      /* Optional filtered access-log destination. */
    Ns_Time      slowThresholds[3]; /* Connection, filter, and queue time. */
    bool         slowEnabled[3];
    Ns_Mutex     lock;         /* Protects file, roll, and buffering state. */
    Ns_RWLock    formatLock;   /* Protects flags and extended-header configuration. */
    const char  *module;
    const char  *server;
    const char  *filename;
    const char  *rollfmt;
    const char  *extendedHeaders;
    const char **requestHeaders;
    const char **responseHeaders;
    const char  *driverPattern;
    TCL_SIZE_T   maxbackup;
    TCL_SIZE_T   nrRequestHeaders;
    TCL_SIZE_T   nrResponseHeaders;
    int          fd;
    unsigned int flags;
    int          maxlines;
    int          curlines;
    struct NS_SOCKADDR_STORAGE  ipv4maskStruct;
    struct sockaddr            *ipv4maskPtr;
#ifdef HAVE_IPV6
    struct NS_SOCKADDR_STORAGE  ipv6maskStruct;
    struct sockaddr            *ipv6maskPtr;
#endif
    Tcl_DString   buffer;
    bool serverRootProcEnabled;
    bool asyncWriterConfigured;
} Log;

/*
 * Local functions defined in this file
 */

static Ns_SchedProc    LogRollCallback;
static Ns_ShutdownProc LogCloseCallback;
static Ns_TraceProc    LogTrace;
static Ns_ArgProc      LogArg;
static Ns_TclTraceProc AddCmds;
static TCL_OBJCMDPROC_T  LogObjCmd;

static Ns_ReturnCode LogFlush(Log *logPtr, Tcl_DString *dsPtr);
static Ns_LogCallbackProc LogOpen;
static Ns_LogCallbackProc LogClose;
static Ns_LogCallbackProc LogRoll;
static Ns_LogCallbackProc SlowLogRoll;

NS_EXPORT Ns_ModuleInitProc Ns_ModuleInit;
NS_EXPORT Ns_ModuleInfoProc Ns_ModuleGetInfo;

/*
 * Provide module build and ABI information for runtime introspection.
 */
NS_EXPORT void
Ns_ModuleGetInfo(Ns_ModuleInfo *infoPtr)
{
    Ns_ModuleInfoInit(infoPtr, NS_MODULE_INFO_VERSION,
                      "nslog",
                      PACKAGE_VERSION,
                      PACKAGE_TAG,
                      "module",
                      1u);
}

static Ns_ReturnCode ParseExtendedHeaders(Log *logPtr, const char *str)
    NS_GNUC_NONNULL(1);
static void
AppendExtHeaders(Tcl_DString *dsPtr, const char **argv, const Ns_Set *set)
    NS_GNUC_NONNULL(1);


/*
 *----------------------------------------------------------------------
 *
 * Ns_ModuleInit --
 *
 *      Module initialization routine.
 *
 * Results:
 *      NS_OK.
 *
 * Side effects:
 *      Log file is opened, trace routine is registered, and, if
 *      configured, log file roll signal and scheduled procedures
 *      are registered.
 *
 *----------------------------------------------------------------------
 */

NS_EXPORT Ns_ReturnCode
Ns_ModuleInit(const char *server, const char *module)
{
    const char   *section;
    Log          *logPtr;
    Tcl_DString   ds;
    static bool   first = NS_TRUE;
    Ns_ReturnCode result;

    NS_NONNULL_ASSERT(module != NULL);

    /*
     * Sanity check to provide a meaningful error instead of a
     * crash. Currently, we do not allow one to register this module globally.
     */
    if (server == NULL) {
        Ns_Fatal("Module %s: requires a concrete server (cannot be used as a global module)",
                 module);
    }

    /*
     * Register the info callbacks just once. This assumes we are
     * called w/o locking from within the server startup.
     */

    if (first) {
        first = NS_FALSE;
        Ns_RegisterProcInfo((ns_funcptr_t)LogRollCallback, "nslog:roll", LogArg);
        Ns_RegisterProcInfo((ns_funcptr_t)LogCloseCallback, "nslog:close", LogArg);
        Ns_RegisterProcInfo((ns_funcptr_t)LogTrace, "nslog:conntrace", LogArg);
        Ns_RegisterProcInfo((ns_funcptr_t)AddCmds, "nslog:initinterp", LogArg);
    }

    Tcl_DStringInit(&ds);

    logPtr = ns_calloc(1u, sizeof(Log));
    /* The loader may pass a temporary Tcl string; retain the module name. */
    logPtr->module = ns_strdup(module);
    logPtr->server = server;
    logPtr->fd = NS_INVALID_FD;
    logPtr->serverRootProcEnabled = Ns_ServerRootProcEnabled(server);
    logPtr->asyncWriterConfigured = Ns_ConfigBool("ns/parameters", "asynclogwriter", NS_TRUE);

    Ns_MutexInit(&logPtr->lock);
    Ns_MutexSetName2(&logPtr->lock, "nslog", server);
    Ns_RWLockInit(&logPtr->formatLock);
    Ns_RWLockSetName2(&logPtr->formatLock, "nslog:format", server);

    Tcl_DStringInit(&logPtr->buffer);

    section = Ns_ConfigSectionPath(NULL, server, module, NS_SENTINEL);

    {
        Tcl_DStringInit(&ds);
        Ns_Log(Notice, "nslog: ModuleInit rootproc enabled %d fd %d server '%s' serverpath <%s> server logdir <%s>",
               logPtr->serverRootProcEnabled,
               logPtr->fd,
               server,
               Ns_ServerPath(&ds, server, NS_SENTINEL),
               Ns_ServerLogDir(server));
        Tcl_DStringSetLength(&ds, 0);
    }

    /*
     * Get parameters from the configuration file. No locking is needed
     * during module initialization; runtime commands are registered below.
     */
    {
        /*
         * Determine the name of the log directory and the absolute filename.
         */
        const char *serverLogDir = Ns_ServerLogDir(server);

        logPtr->filename = Ns_ConfigFilename(section, "file", 4, serverLogDir, "access.log",
                                             NS_FALSE, NS_FALSE);
        /*
         * Create the serverLogDir only when we have no ServerRootProcEnabled.
         */
        Ns_Log(Debug, "logfilename <%s> serverrootproc enabled %d", logPtr->filename,
               logPtr->serverRootProcEnabled);

        if (!logPtr->serverRootProcEnabled) {
            if (Ns_RequireDirectory(serverLogDir) != NS_OK) {
                Ns_Fatal("nslog: log directory '%s' could not be created", serverLogDir);
            }
        }
    }

    if (Ns_NullIfEmpty(Ns_ConfigString(section, "slowlogfile", "")) != NULL) {
        static const char *keys[] = {
            "slowlogconntime", "slowlogfiltertime", "slowlogqueuetime"
        };
        Log *slowPtr = ns_calloc(1u, sizeof(Log));

        slowPtr->fd = NS_INVALID_FD;
        Tcl_DStringInit(&slowPtr->buffer);
        slowPtr->filename = Ns_ConfigFilename(section, "slowlogfile", 11,
                                              Ns_ServerLogDir(server), "",
                                              NS_FALSE, NS_FALSE);
        if (strcmp(slowPtr->filename, logPtr->filename) == 0) {
            Ns_Fatal("nslog: slowlogfile must differ from file");
        }
        logPtr->slowLog = slowPtr;
        for (size_t i = 0u; i < 3u; i++) {
            logPtr->slowEnabled[i] = Ns_ConfigParameterProvided(section, keys[i]);
            if (logPtr->slowEnabled[i]) {
                Ns_ConfigTimeUnitRange(section, keys[i], "0s", 0, 0, LONG_MAX, 0,
                                       &logPtr->slowThresholds[i]);
            }
        }
    }

    logPtr->rollfmt = ns_strcopy(Ns_NullIfEmpty(Ns_ConfigString(section, "rollfmt", "")));
    logPtr->maxbackup = (TCL_SIZE_T)Ns_ConfigIntRange(section, "maxbackup", 100, 1, INT_MAX);
    logPtr->maxlines = Ns_ConfigIntRange(section, "maxbuffer", 0, 0, INT_MAX);
    if (Ns_ConfigBool(section, "formattedtime", NS_TRUE)) {
        logPtr->flags |= LOG_FMTTIME;
    }
    if (Ns_ConfigBool(section, "logcombined", NS_TRUE)) {
        logPtr->flags |= LOG_COMBINED;
    }
    if (Ns_ConfigBool(section, "logreqtime", NS_FALSE)) {
        logPtr->flags |= LOG_REQTIME;
    }
    if (Ns_ConfigBool(section, "logpartialtimes", NS_FALSE)) {
        logPtr->flags |= LOG_PARTIALTIMES;
    }
    if (Ns_ConfigBool(section, "logthreadname", NS_FALSE)) {
        logPtr->flags |= LOG_THREADNAME;
    }
    if (Ns_ConfigBool(section, "suppressquery", NS_FALSE)) {
        logPtr->flags |= LOG_SUPPRESSQUERY;
    }
#ifdef NS_WITH_DEPRECATED
    if (Ns_ConfigParameterProvided(section, "checkforproxy")) {
        Ns_LogDeprecatedParameter(section, "checkforproxy",
                                  "ns/parameter", "reverseproxymode",
                                  NULL);
        if (Ns_ConfigBool(section, "checkforproxy", NS_FALSE)) {
            logPtr->flags |= LOG_CHECKFORPROXY;
        }
    }
#endif
    logPtr->driverPattern = ns_strcopy(Ns_NullIfEmpty(Ns_ConfigString(section, "driver", "")));

    logPtr->ipv4maskPtr = NULL;
#ifdef HAVE_IPV6
    logPtr->ipv6maskPtr = NULL;
#endif
    if (Ns_ConfigBool(section, "masklogaddr", NS_FALSE)) {
        const char* maskString;
        const char *default_ipv4MaskString = "255.255.255.0";
#ifdef HAVE_IPV6
        const char *default_ipv6MaskString = "ff:ff:ff:ff::";
#endif
        logPtr->flags |= LOG_MASKIP;

#ifdef HAVE_IPV6
        maskString = Ns_ConfigGetValue(section, "maskipv6");
        if (maskString == NULL) {
            maskString = default_ipv6MaskString;
        }

        if (ns_inet_pton((struct sockaddr *)&logPtr->ipv6maskStruct, maskString) == 1) {
            logPtr->ipv6maskPtr = (struct sockaddr *)&logPtr->ipv6maskStruct;
        }
#endif
        maskString = Ns_ConfigGetValue(section, "maskipv4");
        if (maskString == NULL) {
            maskString = default_ipv4MaskString;
        }
        if (ns_inet_pton((struct sockaddr *)&logPtr->ipv4maskStruct, maskString) == 1) {
            logPtr->ipv4maskPtr = (struct sockaddr *)&logPtr->ipv4maskStruct;
        }
    }

    /*
     *  Schedule various log roll and shutdown options.
     */

    if (Ns_ConfigBool(section, "rolllog", NS_TRUE)) {
        int hour = Ns_ConfigIntRange(section, "rollhour", 0, 0, 23);

        Ns_ScheduleDaily(LogRollCallback, logPtr,
                         0, hour, 0, NULL);
    }
    if (Ns_ConfigBool(section, "rollonsignal", NS_FALSE)) {
        Ns_RegisterAtSignal((Ns_Callback *)(ns_funcptr_t)LogRollCallback, logPtr);
    }

    /*
     * Parse extended headers; it is just a list of names
     */
    (void)ParseExtendedHeaders(logPtr, Ns_NullIfEmpty(Ns_ConfigString(section, "extendedheaders", "")));

    /*
     *  Open the log and register the trace
     */

    if (!logPtr->serverRootProcEnabled && LogOpen(logPtr) != NS_OK) {
        return NS_ERROR;
    }

    Ns_RegisterServerTrace(server, LogTrace, logPtr);
    Ns_RegisterAtShutdown(LogCloseCallback, logPtr);
    result = Ns_TclRegisterTrace(server, AddCmds, logPtr, NS_TCL_TRACE_CREATE);

    return result;
}

static int
AddCmds(Tcl_Interp *interp, const void *arg)
{
    const Log *logPtr = arg;

    TCL_CREATEOBJCOMMAND(interp, "ns_accesslog", LogObjCmd, ns_const2voidp(logPtr), NULL);
    return TCL_OK;
}

/*
 *----------------------------------------------------------------------
 *
 * ParseExtendedHeaders --
 *
 *      Parse a string specifying the extended parameters and set on success
 *      logPtr->extendedHeaders.
 *
 *      The string might be:
 *
 *       - a Tcl list of plain request header fields, like, e.g.,
 *         {Referer x-forwarded-for}
 *
 *       - a Tcl list of header fields with tags to denote request or response
 *          header fields, like e.g. {req:Referer response:content-type}
 *
 * Results:
 *      None
 *
 * Side effects:
 *      Updating fields in logPtr
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
ParseExtendedHeaders(Log *logPtr, const char *str)
{
    Ns_ReturnCode result = NS_OK;

    NS_NONNULL_ASSERT(logPtr != NULL);

    if (str != NULL) {
        TCL_SIZE_T   argc;
        const char **argv;

        if (Tcl_SplitList(NULL, str, &argc, &argv) != TCL_OK) {
            Ns_Log(Error, "nslog: invalid 'extendedHeaders' parameter: '%s'", str);
            result = NS_ERROR;

        } else {
            int        tagged = 0;
            TCL_SIZE_T i;

            ns_free_const(logPtr->extendedHeaders);
            if (logPtr->requestHeaders != NULL) {
                Tcl_Free((char *) logPtr->requestHeaders);
            }
            if (logPtr->responseHeaders != NULL) {
                Tcl_Free((char *)logPtr->responseHeaders);
            }
            logPtr->extendedHeaders = ns_strdup(str);

            for (i = 0; i < argc; i++) {
                const char *fieldName = argv[i];

                if (strchr(fieldName, ':') != NULL) {
                    tagged ++;
                }
            }
            if (tagged == 0) {
                logPtr->requestHeaders = (const char **)argv;
                logPtr->nrRequestHeaders = argc;
                logPtr->responseHeaders = NULL;
                logPtr->nrResponseHeaders = 0;
            } else {
                Tcl_DString requestHeaderFields, responseHeaderFields;
                static const char requestPrefix[] = "request";
                static const char responsePrefix[] = "response";

                Tcl_DStringInit(&requestHeaderFields);
                Tcl_DStringInit(&responseHeaderFields);


                for (i = 0; i < argc; i++) {
                    const char *fieldName = argv[i];
                    const char *suffix = strchr(fieldName, INTCHAR(':'));

                    if (suffix != NULL) {
                        size_t prefixLength = (size_t)(suffix - fieldName);

                        suffix++;

                        if (prefixLength >= 3u
                            && prefixLength < sizeof(requestPrefix)
                            && strncmp(fieldName, "request", prefixLength) == 0) {
                            Tcl_DStringAppendElement(&requestHeaderFields, suffix);

                        } else if (prefixLength >= 3u
                                   && prefixLength < sizeof(responsePrefix)
                                   && strncmp(fieldName, "response", prefixLength) == 0) {
                            Tcl_DStringAppendElement(&responseHeaderFields, suffix);

                        } else {
                            Ns_Log(Error,
                                   "nslog: ignore invalid entry prefix '%.*s' "
                                   "in extendedHeaders parameter",
                                   (int)prefixLength, fieldName);
                        }

                    } else {
                        /*
                         * No prefix, assume request header field.
                         */
                        Tcl_DStringAppendElement(&requestHeaderFields, fieldName);
                    }
                }

                (void) Tcl_SplitList(NULL, requestHeaderFields.string,
                                     &logPtr->nrRequestHeaders,
                                     &logPtr->requestHeaders);
                (void) Tcl_SplitList(NULL, responseHeaderFields.string,
                                     &logPtr->nrResponseHeaders,
                                     &logPtr->responseHeaders);

                Tcl_DStringFree(&requestHeaderFields);
                Tcl_DStringFree(&responseHeaderFields);
                Tcl_Free((char*)argv);
            }
        }
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * LogObjCmd --
 *
 *      Implements "ns_accesslog".
 *
 * Results:
 *      Standard Tcl result.
 *
 * Side effects:
 *      Depends on command.
 *
 *----------------------------------------------------------------------
 */

static int
LogObjCmd(ClientData clientData, Tcl_Interp *interp, TCL_SIZE_T objc, Tcl_Obj *const* objv)
{
    const char    *strarg;
    int            rc, cmd, result = TCL_OK;
    Tcl_DString    ds;
    Log           *logPtr = clientData;

    enum {
        ROLLFMT, MAXBACKUP, MAXBUFFER, EXTHDRS,
        FLAGS, FILE, ROLL, SCAN
    };
    static const char *const subcmd[] = {
        "rollfmt", "maxbackup", "maxbuffer", "extendedheaders",
        "flags", "file", "roll", "scan", NULL
    };

    if (objc < 2) {
        Tcl_WrongNumArgs(interp, 1, objv, "/subcommand/ ?/arg .../?");
        return TCL_ERROR;
    }
    rc = Tcl_GetIndexFromObj(interp, objv[1], subcmd, "subcommand", 0, &cmd);
    if (rc != TCL_OK) {
        return TCL_ERROR;
    }

    switch (cmd) {

    case SCAN: {
        Tcl_DString path;
        struct stat st;
        NsLogScanDefaults defaults = {0};

        Tcl_DStringInit(&path);
        Ns_MutexLock(&logPtr->lock);
        Tcl_DStringAppend(&path, logPtr->filename, TCL_INDEX_NONE);
        defaults.haveIdentity = stat(path.string, &st) == 0;
        if (defaults.haveIdentity) {
            defaults.device = (Tcl_WideInt)st.st_dev;
            defaults.inode = (Tcl_WideInt)st.st_ino;
        }
        Ns_MutexUnlock(&logPtr->lock);
        defaults.filename = path.string;
        defaults.extendedHeaders = Tcl_NewListObj(0, NULL);
        Tcl_IncrRefCount(defaults.extendedHeaders);
        Ns_RWLockRdLock(&logPtr->formatLock);
        defaults.combined = (logPtr->flags & LOG_COMBINED) != 0u;
        defaults.requestTime = (logPtr->flags & LOG_REQTIME) != 0u;
        defaults.partialTimes = (logPtr->flags & LOG_PARTIALTIMES) != 0u;
        for (TCL_SIZE_T i = 0; i < logPtr->nrRequestHeaders; i++) {
            Tcl_ListObjAppendElement(NULL, defaults.extendedHeaders,
                                     Tcl_ObjPrintf("request:%s", logPtr->requestHeaders[i]));
        }
        for (TCL_SIZE_T i = 0; i < logPtr->nrResponseHeaders; i++) {
            Tcl_ListObjAppendElement(NULL, defaults.extendedHeaders,
                                     Tcl_ObjPrintf("response:%s", logPtr->responseHeaders[i]));
        }
        Ns_RWLockUnlock(&logPtr->formatLock);
        result = NsLogScanObjCmd(interp, objc, objv, &defaults);
        Tcl_DecrRefCount(defaults.extendedHeaders);
        Tcl_DStringFree(&path);
        break;
    }

    case ROLLFMT: {
        const char *fmt = NULL;
        Ns_ObjvSpec largs[] = {
            {"?timeformat", Ns_ObjvString, &fmt, NULL},
            {NULL, NULL, NULL, NULL}
        };

        if (Ns_ParseObjv(NULL, largs, interp, 2, objc, objv) != NS_OK) {
            result = TCL_ERROR;

        } else {
            Ns_MutexLock(&logPtr->lock);

            if (fmt != NULL) {
                ns_free_const(logPtr->rollfmt);
                logPtr->rollfmt = ns_strdup(fmt);
            }
            fmt = logPtr->rollfmt;
            if (fmt != NULL) {
                Tcl_SetObjResult(interp, Tcl_NewStringObj(fmt, TCL_INDEX_NONE));
            }
            Ns_MutexUnlock(&logPtr->lock);
        }
        break;
    }

    case MAXBACKUP: {
        int               nrFiles = -1;
        Ns_ObjvValueRange nrFilesRange = {1, INT_MAX};
        Ns_ObjvSpec largs[] = {
            {"?nrfiles", Ns_ObjvInt, &nrFiles, &nrFilesRange},
            {NULL, NULL, NULL, NULL}
        };

        if (Ns_ParseObjv(NULL, largs, interp, 2, objc, objv) != NS_OK) {
            result = TCL_ERROR;

        } else {
            Ns_MutexLock(&logPtr->lock);
            if (nrFiles != -1) {
                logPtr->maxbackup = (TCL_SIZE_T)nrFiles;
            } else {
                nrFiles = (int)logPtr->maxbackup;
            }
            Ns_MutexUnlock(&logPtr->lock);
            Tcl_SetObjResult(interp, Tcl_NewIntObj(nrFiles));
        }
        break;
    }

    case MAXBUFFER: {
        int               nrLines = -1;
        Ns_ObjvValueRange nrLinesRange = {0, INT_MAX};
        Ns_ObjvSpec largs[] = {
            {"?nrlines", Ns_ObjvInt, &nrLines, &nrLinesRange},
            {NULL, NULL, NULL, NULL}
        };

        if (Ns_ParseObjv(NULL, largs, interp, 2, objc, objv) != NS_OK) {
            result = TCL_ERROR;

        } else {

            Ns_MutexLock(&logPtr->lock);
            if (nrLines != -1) {
                logPtr->maxlines = nrLines;
            } else {
                nrLines = logPtr->maxlines;
            }
            Ns_MutexUnlock(&logPtr->lock);
            Tcl_SetObjResult(interp, Tcl_NewIntObj(nrLines));
        }
        break;
    }

    case EXTHDRS: {
        char       *headers = NULL;
        Ns_ObjvSpec largs[] = {
            {"?headers", Ns_ObjvString, &headers, NULL},
            {NULL, NULL, NULL, NULL}
        };

        if (Ns_ParseObjv(NULL, largs, interp, 2, objc, objv) != NS_OK) {
            result = TCL_ERROR;

        } else {

            Ns_RWLockWrLock(&logPtr->formatLock);
            if (headers != NULL) {
                if (ParseExtendedHeaders(logPtr, headers) != NS_OK) {
                    Ns_TclPrintfResult(interp, "invalid header specification: '%s'", headers);
                }
            }
            if (result == TCL_OK) {
                Tcl_SetObjResult(interp, Tcl_NewStringObj(logPtr->extendedHeaders, TCL_INDEX_NONE));
            }
            Ns_RWLockUnlock(&logPtr->formatLock);
        }
        break;
    }

    case FLAGS: {
        char       *flagString = NULL;
        Ns_ObjvSpec largs[] = {
            {"?flags", Ns_ObjvString, &flagString, NULL},
            {NULL, NULL, NULL, NULL}
        };

        if (Ns_ParseObjv(NULL, largs, interp, 2, objc, objv) != NS_OK) {
            result = TCL_ERROR;

        } else {
            unsigned int flags;

            Tcl_DStringInit(&ds);
            if (flagString != NULL) {
                flags = 0u;
                Tcl_DStringAppend(&ds, flagString, TCL_INDEX_NONE);
                Ns_StrToLower(ds.string);
                if (strstr(ds.string, "logcombined")) {
                    flags |= LOG_COMBINED;
                }
                if (strstr(ds.string, "formattedtime")) {
                    flags |= LOG_FMTTIME;
                }
                if (strstr(ds.string, "logreqtime")) {
                    flags |= LOG_REQTIME;
                }
                if (strstr(ds.string, "logpartialtimes")) {
                    flags |= LOG_PARTIALTIMES;
                }
#ifdef NS_WITH_DEPRECATED
                if (strstr(ds.string, "checkforproxy")) {
                    flags |= LOG_CHECKFORPROXY;
                }
#endif
                if (strstr(ds.string, "suppressquery")) {
                    flags |= LOG_SUPPRESSQUERY;
                }
                Tcl_DStringSetLength(&ds, 0);

                Ns_RWLockWrLock(&logPtr->formatLock);
                logPtr->flags = flags;
                Ns_RWLockUnlock(&logPtr->formatLock);

            } else {
                Ns_RWLockRdLock(&logPtr->formatLock);
                flags = logPtr->flags;
                Ns_RWLockUnlock(&logPtr->formatLock);
            }

            if ((flags & LOG_COMBINED)) {
                Tcl_DStringAppend(&ds, "logcombined ", TCL_INDEX_NONE);
            }
            if ((flags & LOG_FMTTIME)) {
                Tcl_DStringAppend(&ds, "formattedtime ", TCL_INDEX_NONE);
            }
            if ((flags & LOG_REQTIME)) {
                Tcl_DStringAppend(&ds, "logreqtime ", TCL_INDEX_NONE);
            }
            if ((flags & LOG_PARTIALTIMES)) {
                Tcl_DStringAppend(&ds, "logpartialtimes ", TCL_INDEX_NONE);
            }
#ifdef NS_WITH_DEPRECATED
            if ((flags & LOG_CHECKFORPROXY)) {
                Tcl_DStringAppend(&ds, "checkforproxy ", TCL_INDEX_NONE);
            }
#endif
            if ((flags & LOG_SUPPRESSQUERY)) {
                Tcl_DStringAppend(&ds, "suppressquery ", TCL_INDEX_NONE);
            }
            Tcl_DStringResult(interp, &ds);
        }
        break;
    }


    case FILE: {
        char       *filepath = NULL;
        Ns_ObjvSpec largs[] = {
            {"?filepath", Ns_ObjvString, &filepath, NULL},
            {NULL, NULL, NULL, NULL}
        };

        if (Ns_ParseObjv(NULL, largs, interp, 2, objc, objv) != NS_OK) {
            result = TCL_ERROR;
        } else {
            if (filepath != NULL && NsAsyncWriterQueueDisable(NS_FALSE) != NS_OK) {
                Ns_TclPrintfResult(interp, "could not drain async writer before changing log file");
                return TCL_ERROR;
            }
            Ns_MutexLock(&logPtr->lock);

            if (filepath != NULL) {
                Tcl_DStringInit(&ds);
                if (Ns_PathIsAbsolute(filepath) == NS_FALSE) {
                    Ns_HomePath(&ds, filepath, NS_SENTINEL);
                    strarg = ds.string;
                } else {
                    strarg = filepath;
                }
                LogClose(logPtr);
                ns_free_const(logPtr->filename);
                logPtr->filename = ns_strdup(strarg);
                Tcl_DStringFree(&ds);
                LogOpen(logPtr);
            }

            Tcl_SetObjResult(interp, Tcl_NewStringObj(logPtr->filename, TCL_INDEX_NONE));
            Ns_MutexUnlock(&logPtr->lock);
            if (filepath != NULL) {
                NsAsyncWriterQueueEnable();
            }
        }
        break;
    }

    case ROLL: {
        char       *filepath = NULL;
        Ns_ObjvSpec largs[] = {
            {"?filepath", Ns_ObjvString, &filepath, NULL},
            {NULL, NULL, NULL, NULL}
        };

        if (Ns_ParseObjv(NULL, largs, interp, 2, objc, objv) != NS_OK) {
            result = TCL_ERROR;
        } else {
            Ns_ReturnCode status = NS_ERROR;

            /* Stop admission and drain before taking the producer mutex.
             * This also covers explicit-path rotation, which bypasses LogRoll.
             */
            if (NsAsyncWriterQueueDisable(NS_FALSE) != NS_OK) {
                Ns_TclPrintfResult(interp, "could not drain async writer before rolling log file");
                return TCL_ERROR;
            }
            Ns_MutexLock(&logPtr->lock);
            if (filepath == NULL) {
                status = LogRoll(logPtr);
            } else  {
                if (Tcl_FSAccess(objv[2], F_OK) == 0) {
                    status = Ns_RollFile(filepath, logPtr->maxbackup);
                } else {
                    Tcl_Obj *path = Tcl_NewStringObj(logPtr->filename, TCL_INDEX_NONE);

                    Tcl_IncrRefCount(path);
                    rc = Tcl_FSRenameFile(path, objv[2]);
                    Tcl_DecrRefCount(path);
                    if (rc != 0) {
                        status = NS_ERROR;
                    } else {
                        LogFlush(logPtr, &logPtr->buffer);
                        status = LogOpen(logPtr);
                    }
                }
            }
            if (filepath != NULL && status == NS_OK && SlowLogRoll(logPtr) != NS_OK) {
                status = NS_ERROR;
            }
            if (status != NS_OK) {
                Ns_TclPrintfResult(interp, "could not roll \"%s\": %s",
                                   logPtr->filename, Tcl_PosixError(interp));
            }
            Ns_MutexUnlock(&logPtr->lock);
            NsAsyncWriterQueueEnable();
            if (status != NS_OK) {
                result = TCL_ERROR;
            }
        }
        break;
    }
    }
    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * AppendExtHeaders --
 *
 *      Append named extended header fields from provided set to log entry.
 *
 * Results:
 *      None
 *
 * Side effects:
 *      Append to Tcl_DString
 *
 *----------------------------------------------------------------------
 */

static void
AppendExtHeaders(Tcl_DString *dsPtr, const char **argv, const Ns_Set *set)
{
    NS_NONNULL_ASSERT(dsPtr != NULL);

    if (set != NULL && argv != NULL) {
        const char **h;

        for (h = argv; *h != NULL; h++) {
            const char *p;

            Tcl_DStringAppend(dsPtr, " \"", 2);
            p = Ns_SetIGet(set, *h);
            if (p != NULL) {
                Ns_DStringAppendEscaped(dsPtr, p);
            }
            Tcl_DStringAppend(dsPtr, "\"", 1);
        }
    }
}

/*
 *----------------------------------------------------------------------
 *
 * LogTrace --
 *
 *      Trace routine for appending the access.log with the current
 *      connection results.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Entry is appended to the open log.
 *
 *----------------------------------------------------------------------
 */
static void
LogTrace(void *arg, Ns_Conn *conn)
{
    Log          *logPtr = arg;
    const char   *user, *peerAddr, *driverName, *server, *fullFilename = NULL;
    int           n, fd;
    Ns_ReturnCode status;
    Tcl_DString   ds, *dsPtr = &ds;
    char          ipString[NS_IPADDR_SIZE], buffer[PIPE_BUF], *bufferPtr = NULL;
    size_t        bufferSize = 0u;
    unsigned int  flags;
    bool          selected = NS_FALSE;
    struct NS_SOCKADDR_STORAGE  ipStruct, maskedStruct;
    struct sockaddr            *maskPtr = NULL,
        *ipPtr     = (struct sockaddr *)&ipStruct,
        *maskedPtr = (struct sockaddr *)&maskedStruct;

    driverName = Ns_ConnDriverName(conn);
    Ns_Log(Debug, "nslog called with driver pattern '%s' via driver '%s' req: %s",
           logPtr->driverPattern, driverName, conn->request.line);

    if (logPtr->driverPattern != NULL
        && Tcl_StringMatch(driverName, logPtr->driverPattern) == 0
        ) {
        /*
         * This is not for us.
         */
        return;
    }
    if (logPtr->slowLog != NULL) {
        Ns_Time acceptTime, queueTime, filterTime, runTime, connTime;
        const Ns_Time *times[3];

        Ns_ConnTimeSpans(conn, &acceptTime, &queueTime, &filterTime, &runTime);
        connTime.sec = filterTime.sec + runTime.sec;
        connTime.usec = filterTime.usec + runTime.usec;
        if (connTime.usec >= 1000000) {
            connTime.sec++;
            connTime.usec -= 1000000;
        }
        times[0] = &connTime;
        times[1] = &filterTime;
        times[2] = &queueTime;
        for (size_t i = 0u; i < 3u; i++) {
            if (logPtr->slowEnabled[i]
                && Ns_DiffTime(times[i], &logPtr->slowThresholds[i], NULL) > 0) {
                selected = NS_TRUE;
            }
        }
    }
    server = Ns_ConnServer(conn);
    peerAddr = Ns_ConnConfiguredPeerAddr(conn);

    Tcl_DStringInit(dsPtr);

    /*
     * Formatting configuration is read-only for almost every request.
     * Multiple request threads can therefore format concurrently.
     */
    Ns_RWLockRdLock(&logPtr->formatLock);

    flags = logPtr->flags;

    /*
     * Append the peer address.
     */
#ifdef NS_WITH_DEPRECATED
    if ((flags & LOG_CHECKFORPROXY) != 0u) {
        /*
         * This branch is deprecated and kept only for backward
         * compatibility (added Dec 2020).
         */
        peerAddr = Ns_ConnForwardedPeerAddr(conn);
        if (*peerAddr == '\0') {
            peerAddr = Ns_ConnPeerAddr(conn);
        }
    }
#endif

    /*
     * Check if the actual IP address can be converted to internal format (this
     * should be always possible).
     */
    if (((flags & LOG_MASKIP) != 0u)
        && (ns_inet_pton(ipPtr, peerAddr) == 1)
        ) {

        /*
         * Depending on the class of the IP address, use the appropriate mask.
         */
        if (ipPtr->sa_family == AF_INET) {
            maskPtr = logPtr->ipv4maskPtr;
        }
#ifdef HAVE_IPV6
        if (ipPtr->sa_family == AF_INET6) {
            maskPtr = logPtr->ipv6maskPtr;
        }
#endif
        /*
         * If the mask is non-null, the IP "anonymizing" was configured.
         */
        if (maskPtr != NULL) {
            Ns_SockaddrMask(ipPtr, maskPtr, maskedPtr);
            ns_inet_ntop(maskedPtr, ipString, NS_IPADDR_SIZE);
            peerAddr = ipString;
        }
    }

    Tcl_DStringAppend(dsPtr, peerAddr, TCL_INDEX_NONE);

    /*
     * Append the thread name, if requested.
     * This eases to link access log with system log entries.
     */
    Tcl_DStringAppend(dsPtr, " ", 1);
    if ((flags & LOG_THREADNAME) != 0) {
        Tcl_DStringAppend(dsPtr, Ns_ThreadGetName(), TCL_INDEX_NONE);
        Tcl_DStringAppend(dsPtr, " ", 1);
    } else {
        Tcl_DStringAppend(dsPtr, "- ", 2);
    }

    /*
     * Append the authorized user, if any. Watch usernames
     * with embedded blanks; we must properly quote them.
     */

    user = Ns_ConnAuthUser(conn);
    if (user == NULL) {
        Tcl_DStringAppend(dsPtr, "- ", 2);
    } else {
        int quote = 0;

        for (const char *p = user; *p && !quote; p++) {
            quote = (CHARTYPE(space, *p) != 0);
        }
        if (quote != 0) {
            Tcl_DStringAppend(dsPtr, "\"", 1);
            Tcl_DStringAppend(dsPtr, user, TCL_INDEX_NONE);
            Tcl_DStringAppend(dsPtr, "\" ", 2);
        } else {
            Tcl_DStringAppend(dsPtr, user, TCL_INDEX_NONE);
            Tcl_DStringAppend(dsPtr, " ", 1);
        }
    }

    /*
     * Append a common log format timestamp including GMT offset
     */

    if (!(flags & LOG_FMTTIME)) {
        Ns_DStringPrintf(dsPtr, "[%" PRId64 "]", (int64_t) time(NULL));
    } else {
        char buf[41]; /* Big enough for Ns_LogTime(). */

        Ns_LogTime(buf);
        Tcl_DStringAppend(dsPtr, buf, TCL_INDEX_NONE);
    }

    /*
     * Append the request line plus query data (if configured)
     */

    if (likely(conn->request.line != NULL)) {
        const char *string = (flags & LOG_SUPPRESSQUERY) ?
            conn->request.url :
            conn->request.line;

        Tcl_DStringAppend(dsPtr, " \"", 2);
        if (likely(string != NULL)) {
            Ns_DStringAppendEscaped(dsPtr, string);
        }
        Tcl_DStringAppend(dsPtr, "\" ", 2);

    } else {
        Tcl_DStringAppend(dsPtr, " \"\" ", 4);
    }

    /*
     * Construct and append the HTTP status code and bytes sent
     */

    n = Ns_ConnResponseStatus(conn);
    Ns_DStringPrintf(dsPtr, "%d %" PRIdz, (n != 0) ? n : 200, Ns_ConnContentSent(conn));

    /*
     * Append the referrer (using the misspelled header field "Referer") and
     * user-agent headers (if any)
     */

    if ((flags & LOG_COMBINED)) {
        const char *headerValue;

        Tcl_DStringAppend(dsPtr, " \"", 2);
        headerValue = Ns_SetIGet(conn->headers, "referer");
        if (headerValue != NULL) {
            Ns_DStringAppendEscaped(dsPtr, headerValue);
        }
        Tcl_DStringAppend(dsPtr, "\" \"", 3);
        headerValue = Ns_SetIGet(conn->headers, "user-agent");
        if (headerValue != NULL) {
            Ns_DStringAppendEscaped(dsPtr, headerValue);
        }
        Tcl_DStringAppend(dsPtr, "\"", 1);
    }

    /*
     * Append the request's elapsed time and queue time (if enabled)
     */

    if ((flags & LOG_REQTIME) != 0u) {
        Ns_Time reqTime, now;
        Ns_GetTime(&now);
        Ns_DiffTime(&now, Ns_ConnStartTime(conn), &reqTime);
        Tcl_DStringAppend(dsPtr, " ", 1);
        Ns_DStringAppendTime(dsPtr, &reqTime);

    }

    if ((flags & LOG_PARTIALTIMES) != 0u) {
        Ns_Time  acceptTime, queueTime, filterTime, runTime;
        Ns_Time *startTimePtr =  Ns_ConnStartTime(conn);

        Ns_ConnTimeSpans(conn, &acceptTime, &queueTime, &filterTime, &runTime);

        Tcl_DStringAppend(dsPtr, " \"", 2);
        Ns_DStringAppendTime(dsPtr, startTimePtr);
        Tcl_DStringAppend(dsPtr, " ", 1);
        Ns_DStringAppendTime(dsPtr, &acceptTime);
        Tcl_DStringAppend(dsPtr, " ", 1);
        Ns_DStringAppendTime(dsPtr, &queueTime);
        Tcl_DStringAppend(dsPtr, " ", 1);
        Ns_DStringAppendTime(dsPtr, &filterTime);
        Tcl_DStringAppend(dsPtr, " ", 1);
        Ns_DStringAppendTime(dsPtr, &runTime);
        Tcl_DStringAppend(dsPtr, "\"", 1);
    }

    /*
     * Append the extended headers (if any)
     */
    AppendExtHeaders(dsPtr, logPtr->requestHeaders, conn->headers);
    AppendExtHeaders(dsPtr, logPtr->responseHeaders, conn->outputheaders);

    Ns_RWLockUnlock(&logPtr->formatLock);

    for (TCL_SIZE_T l = 0; l < dsPtr->length; l++) {
        /*
         * Quick fix to disallow terminal escape characters in the log
         * file. See e.g. http://www.securityfocus.com/bid/37712/info
         */
        if (unlikely(dsPtr->string[l] == 0x1b)) {
            dsPtr->string[l] = 7; /* bell */
        }
    }

    Ns_Log(Ns_LogAccessDebug, "%s", dsPtr->string);

    /*
     * Append the trailing newline.  The record is now complete and dsPtr is
     * thread-local.
     */
    Tcl_DStringAppend(dsPtr, "\n", 1);

    {
        Tcl_DString *writeDsPtr = NULL, pathDs, slowRecord, *pathDsPtr = NULL;
        void  *preparedWrite = NULL;
        void  *wakeToken     = NULL;
        size_t preparedSize  = 0u;

        if (logPtr->serverRootProcEnabled) {
            const char *section  = Ns_ConfigSectionPath(NULL, server, logPtr->module, NS_SENTINEL);
            const char *filename = Ns_ConfigString(section, "file", "access.log");

            pathDsPtr = &pathDs;
            Tcl_DStringInit(pathDsPtr);
            fullFilename = Ns_LogPath(pathDsPtr, server, filename);
        }

        /*
         * maxlines is configuration state and does not change after module
         * initialization. In the unbuffered case, dsPtr already contains the
         * complete record, so allocation and copying can happen without holding
         * the nslog mutex.
         */
        if (logPtr->maxlines == 0 && logPtr->asyncWriterConfigured) {
            preparedSize = (size_t)dsPtr->length;
            preparedWrite = NsAsyncWritePrepare(dsPtr->string, preparedSize);
        }

        Tcl_DStringInit(&slowRecord);
        if (selected) {
            Tcl_DStringAppend(&slowRecord, dsPtr->string, dsPtr->length);
        }
        Ns_MutexLock(&logPtr->lock);

        /*
         * Select fd while protected against log rolling.
         */
        if (logPtr->serverRootProcEnabled && fullFilename != NULL) {
            fd = Ns_ServerLogGetFd(server, logType, fullFilename);
        } else {
            fd = logPtr->fd;
        }

        if (logPtr->maxlines == 0) {
            writeDsPtr = dsPtr;

        } else {
            Tcl_DStringAppend(&logPtr->buffer,
                              dsPtr->string, dsPtr->length);

            if (++logPtr->curlines > logPtr->maxlines) {
                writeDsPtr = &logPtr->buffer;
                logPtr->curlines = 0;
            }
        }

        if (writeDsPtr == NULL) {
            status = NS_OK;

        } else {
            bufferSize = (size_t)writeDsPtr->length;

            if (preparedWrite != NULL) {
                /*
                 * This can only be the unbuffered dsPtr case. Allocation and copying
                 * have already happened outside logPtr->lock.
                 */
                assert(writeDsPtr == dsPtr);
                assert(bufferSize == preparedSize);

                /*
                 * NsAsyncWriteSubmit() consumes preparedWrite on every return
                 * path, including an invalid descriptor or synchronous fallback.
                 */
                status = NsAsyncWriteSubmit(fd, preparedWrite, &wakeToken);
                preparedWrite = NULL;

            } else if (logPtr->asyncWriterConfigured) {
                /*
                 * Buffered asynchronous case. The shared buffer cannot be prepared
                 * outside logPtr->lock.
                 */
                if (fd >= 0) {
                    status = NsAsyncWrite(fd, writeDsPtr->string, bufferSize);
                } else {
                    status = NS_ERROR;
                }

                /*
                 * NsAsyncWrite() has either copied or synchronously consumed the
                 * contents.
                 */
                if (writeDsPtr == &logPtr->buffer) {
                    Tcl_DStringSetLength(writeDsPtr, 0);
                }

            } else if (bufferSize < PIPE_BUF) {
                /*
                 * Defer the small synchronous write until after releasing the
                 * nslog lock.
                 */
                if (writeDsPtr == &logPtr->buffer) {
                    memcpy(buffer, writeDsPtr->string, bufferSize);
                    bufferPtr = buffer;
                    Tcl_DStringSetLength(writeDsPtr, 0);
                } else {
                    bufferPtr = writeDsPtr->string;
                }
                status = NS_OK;

            } else {
                /*
                 * LogFlush() performs the serialized synchronous write and retains
                 * its existing responsibility for resetting the supplied buffer.
                 */
                status = LogFlush(logPtr, writeDsPtr);
            }
        }

        /*
         * Bring OpenACS style long-call monitoring to plain NaviServer: select on
         * any configured threshold, but reuse the exact access-log record.
         * Serialize descriptor selection and submission with both log rolls.
         */
        if (selected) {
            int         slowFd = logPtr->slowLog->fd;
            Tcl_DString slowPath;

            Tcl_DStringInit(&slowPath);
            if (logPtr->serverRootProcEnabled) {
                const char *section = Ns_ConfigSectionPath(NULL, server, logPtr->module, NS_SENTINEL);
                const char *name    = Ns_ConfigString(section, "slowlogfile", "");
                const char *path    = Ns_LogPath(&slowPath, server, name);

                slowFd = Ns_ServerLogGetFd(server, slowLogType, path);
            }
            if (slowFd >= 0) {
                (void)NsAsyncWrite(slowFd, slowRecord.string, (size_t)slowRecord.length);
            }
            Tcl_DStringFree(&slowPath);
        }

        Ns_MutexUnlock(&logPtr->lock);

        Tcl_DStringFree(&slowRecord);
        if (wakeToken != NULL) {
            NsAsyncWriteWake(wakeToken);
        }

        if (pathDsPtr != NULL) {
            Tcl_DStringFree(pathDsPtr);
        }
    }
    (void)status;

    /*
     * A non-NULL bufferPtr denotes a small synchronous write deliberately
     * deferred until after releasing the nslog lock. Since no asynchronous
     * writer is configured on this path, NsAsyncWrite() performs its synchronous
     * fallback, including partial-write handling and direct error reporting.
     * Keeping the call outside the lock prevents blocked file I/O from delaying
     * other access-log producers.
     */
    if (bufferPtr != NULL && fd >= 0 && bufferSize > 0u) {
        (void)NsAsyncWrite(fd, bufferPtr, bufferSize);
    }

    Tcl_DStringFree(dsPtr);
}


/*
 *----------------------------------------------------------------------
 *
 * LogOpen --
 *
 *      Open the access log, closing previous log if opened.
 *      Assume caller is holding the log mutex.
 *
 * Results:
 *      NS_OK or NS_ERROR.
 *
 * Side effects:
 *      Log re-opened.
 *
 *----------------------------------------------------------------------
 */

static Ns_ReturnCode
LogOpen(void *arg)
{
    int           fd;
    Ns_ReturnCode status;
    Log          *logPtr = (Log *)arg;

    fd = ns_open(logPtr->filename, O_APPEND | O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd == NS_INVALID_FD) {
        Ns_Log(Error, "nslog: error '%s' opening '%s'",
               strerror(errno), logPtr->filename);
        status = NS_ERROR;
    } else {
        status = NS_OK;
        if (logPtr->fd >= 0) {
            ns_close(logPtr->fd);
        }

        logPtr->fd = fd;
        Ns_Log(Notice, "nslog: opened '%s'", logPtr->filename);
    }

    if (status == NS_OK && logPtr->slowLog != NULL) {
        status = LogOpen(logPtr->slowLog);
    }
    return status;
}


/*
 *----------------------------------------------------------------------
 *
 * LogClose --
 *
 *      Flush and/or close the log.
 *      Assume caller is holding the log mutex.
 *
 * Results:
 *      NS_TRUE or NS_FALSE if log was closed.
 *
 * Side effects:
 *      Buffer entries, if any, are flushed.
 *
 *----------------------------------------------------------------------
 */

static Ns_ReturnCode
LogClose(void *arg)
{
    Ns_ReturnCode status = NS_OK;
    Log          *logPtr = arg;

    if (logPtr->slowLog != NULL) {
        if (logPtr->serverRootProcEnabled) {
            status = Ns_ServerLogCloseAll(logPtr->server, slowLogType);
        } else {
            status = LogClose(logPtr->slowLog);
        }
    }
    if (logPtr->serverRootProcEnabled) {
        if (Ns_ServerLogCloseAll(logPtr->server, logType) != NS_OK) {
            status = NS_ERROR;
        }
    }

    if (logPtr->fd >= 0) {
        status = LogFlush(logPtr, &logPtr->buffer);
        ns_close(logPtr->fd);
        logPtr->fd = NS_INVALID_FD;
        Tcl_DStringFree(&logPtr->buffer);
        Ns_Log(Notice, "nslog: closed '%s'", logPtr->filename);
    }

    return status;
}


/*
 *----------------------------------------------------------------------
 *
 * LogFlush --
 *
 *      Flush a log buffer to the open log file.
 *      Assume caller is holding the log mutex.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Will disable the log on error.
 *
 *----------------------------------------------------------------------
 */

static Ns_ReturnCode
LogFlush(Log *logPtr, Tcl_DString *dsPtr)
{
    TCL_SIZE_T len = dsPtr->length;
    char      *buf = dsPtr->string;

    if (len > 0) {
        if (logPtr->fd >= 0 && ns_write(logPtr->fd, buf, (size_t)len) != (ssize_t)len) {
            Ns_Log(Error, "nslog: logging disabled: ns_write() failed: '%s'",
                   strerror(errno));
            ns_close(logPtr->fd);
            logPtr->fd = NS_INVALID_FD;
        }
        Tcl_DStringSetLength(dsPtr, 0);
    }

    return (logPtr->fd == NS_INVALID_FD) ? NS_ERROR : NS_OK;
}

/* Roll the optional destination with the main log's policy and mutex. */
static Ns_ReturnCode
SlowLogRoll(void *arg)
{
    Log *logPtr = arg;
    Ns_ReturnCode status = NS_OK;

    if (logPtr->slowLog != NULL) {
        Ns_ReturnCode slowStatus;

        if (logPtr->serverRootProcEnabled) {
            slowStatus = Ns_ServerLogRollAll(logPtr->server, slowLogType,
                                             logPtr->rollfmt, logPtr->maxbackup);
        } else {
            slowStatus = Ns_RollFileCondFmt(LogOpen, LogClose, logPtr->slowLog,
                                            logPtr->slowLog->filename,
                                            logPtr->rollfmt, logPtr->maxbackup);
        }
        if (slowStatus != NS_OK) {
            status = NS_ERROR;
        }
    }

    return status;
}


/*
 *----------------------------------------------------------------------
 *
 * LogRoll --
 *
 *      Roll and re-open the access log.  This procedure is scheduled
 *      and/or registered at signal catching.
 *
 *      Assume caller is holding the log mutex.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Files are rolled to new names.
 *
 *----------------------------------------------------------------------
 */

static Ns_ReturnCode
LogRoll(void *arg)
{
    Ns_ReturnCode status;
    Log          *logPtr = (Log *)arg;

    Ns_Log(Notice, "nslog: roll server '%s', rootproc enabled %d",
           logPtr->server, logPtr->serverRootProcEnabled);

    if (logPtr->serverRootProcEnabled) {
        status = Ns_ServerLogRollAll(logPtr->server, logType, logPtr->rollfmt, logPtr->maxbackup);

    } else {
        status = Ns_RollFileCondFmt(LogOpen, LogClose, logPtr,
                                    logPtr->filename,
                                    logPtr->rollfmt,
                                    logPtr->maxbackup);
    }

    if (SlowLogRoll(logPtr) != NS_OK) {
        status = NS_ERROR;
    }

    return status;
}


/*
 *----------------------------------------------------------------------
 *
 * LogCloseCallback, LogRollCallback -
 *
 *      Close or roll the log.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      See LogClose and LogRoll.
 *
 *----------------------------------------------------------------------
 */

static void
LogCallbackProc(Ns_LogCallbackProc proc, void *arg, const char *desc)
{
    Ns_ReturnCode status;
    Log          *logPtr = arg;

    status = NsAsyncWriterQueueDisable(NS_FALSE);
    if (status == NS_OK) {
        Ns_MutexLock(&logPtr->lock);
        status =(*proc)(logPtr);
        Ns_MutexUnlock(&logPtr->lock);
        NsAsyncWriterQueueEnable();
    }

    if (status != NS_OK) {
        Ns_Log(Error, "nslog: failed: %s '%s': '%s'", desc, logPtr->filename,
               strerror(Tcl_GetErrno()));
    }
}

static void
LogCloseCallback(const Ns_Time *toPtr, void *arg)
{
    if (toPtr == NULL) {
        LogCallbackProc(LogClose, arg, "close");
    }
}

static void
LogRollCallback(void *arg, int UNUSED(id))
{
    LogCallbackProc(LogRoll, arg, "roll");
}


/*
 *----------------------------------------------------------------------
 *
 * LogArg --
 *
 *      Copy log filename as argument for callback introspection queries.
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
LogArg(Tcl_DString *dsPtr, const void *arg)
{
    const Log *logPtr = arg;

    Tcl_DStringAppendElement(dsPtr, logPtr->filename);
}

/*
 * Local Variables:
 * mode: c
 * c-basic-offset: 4
 * fill-column: 78
 * indent-tabs-mode: nil
 * End:
 */
