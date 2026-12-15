########################################################################
#
# Section 1 -- Global NaviServer parameters (ns/parameters)
#
########################################################################

ns_section ns/parameters {

    #
    # General server settings
    #
    ns_param    home                $home
    ns_param    logdir              $logdir
    #ns_param    bindir             bin
    ns_param    tcllibrary          tcl
    #ns_param    pidfile             ${home}/logs/nsd.pid

    # Parameter for controlling caching via ns_cache. Potential values
    # are "full" or "none", future versions might allow as well
    # "cluster".  The value of "none" makes ns_cache operations to
    # no-ops, this is a very conservative value for clusters.
    #
    # ns_param  cachingmode      "none"      ;# default: "full"

    #ns_param    progressminsize     1MB      ;# default: 0
    #ns_param    listenbacklog       256      ;# default: 32; backlog for ns_socket commands

    # Reject output operations on already closed or detached connections (e.g. subsequent ns_return statements)
    #ns_param    rejectalreadyclosedconn false;# default: true

    #
    # Tcl settings
    #
    #ns_param    tclinitlock         true     ;# default: false
    #ns_param    concurrentinterpcreate false ;# default: true

    # Limit concurrent blueprint updates for existing interpreters after a reload.
    #ns_param    maxconcurrentupdates 5 ;# default: 1000 (effectively disables the limit)

    #
    # Log writer and mutex diagnostics
    #
    #ns_param    asynclogwriter              false  ;# default: true; offload log-file writes to the asynchronous writer
    #ns_param    asynclogwriterbatchsize     64kB   ;# default: 0 (disabled); maximum staging buffer
    #ns_param    asynclogwriterflushinterval 10ms   ;# default: 10ms; maximum collection time per batch
    #ns_param    mutexlocktrace              true   ;# default: false; report mutex waits above 100ms to stderr

    #
    # Log settings (systemlog aka nsd.log, former error.log)
    #
    #ns_param    systemlog           nsd.log  ;# default: nsd.log
    #ns_param    logdebug            true     ;# default: false
    #ns_param    logrollonsignal     false    ;# default: true
    #ns_param    logrollfmt          %Y-%m-%d ;# format appended to log filename
    #ns_param    logsec              false    ;# add timestamps in second resolution (default: true)
    #ns_param    logusec             true     ;# add timestamps in microsecond (usec) resolution (default: false)
    #ns_param    logusecdiff         true     ;# add timestamp diffs since in microsecond (usec) resolution (default: false)
    #ns_param    logthread           false    ;# add thread-info the log file lines (default: true)
    #ns_param    sanitizelogfiles    1        ;# default: 2; 0: none, 1: full, 2: human-friendly, 3: 2 with tab expansion
    #ns_param    logdeduplicate      true     ;# default: false; collapse multiple identical log lines from a thread

    #
    # Encoding settings
    #
    # ns_param   OutputCharset       utf-8
    # ns_param   URLCharset          utf-8
    ns_param     formfallbackcharset iso8859-1 ;# retry with this charset in case of failures

    #
    # Jobs settings
    #
    ns_param     jobsperthread       1000     ;# default: 0
    #ns_param    jobtimeout          0s       ;# default: 5m
    ns_param     joblogminduration   100s     ;# default: 1s
    #ns_param     schedthreads       2        ;# retained workers; 0: one-shot, -1: unlimited (previous behavior); default: 2
    ns_param     schedsperthread     1000     ;# number of jobs before restart; default: 0 (no auto restart)
    #ns_param    schedlogminduration 2s       ;# print warnings when scheduled job takes longer than that

    #ns_param    dbcloseonexit       off      ;# default: off; from nsdb

    #
    # Configure the number of task threads for ns_http
    #
    # ns_param   nshttptaskthreads   2        ;# default: 1; number of task threads for ns_http
}

# Optional process-wide diagnostics (requires NSF/NX). Runtime ns_stats
# commands can change these startup settings until the next restart.
# Configure an nsdbsqlite pool separately before setting historyPool.
ns_section ns/stats {
    ns_param sampling         false
    ns_param samplingInterval 10s
    #ns_param server           default
    #ns_param historyPool      ns_stats
    #ns_param historyRetention 24h
    #ns_param historyMaxBytes  64MiB
}

# SQLite history connection policy belongs to its configured pool:
# ns_section ns/db/pool/ns_stats {
#     ns_param journalMode WAL
#     ns_param synchronous NORMAL
# }


ns_section ns/reverseproxymode {
    #
    # Enable this mode when NaviServer is running behind trusted
    # reverse proxies or load balancers. These settings affect the
    # effective client peer address used by access logs and APIs that
    # report peer-address information.
    #
    ns_param enabled $reverseproxymode
    #
    # When defining "trustedservers", the x-forwarded-for header field
    # is only accepted in requests received from one of the specified
    # servers. The list of servers can be provided by using IP
    # addresses or CIDR masks. Additionally, the processing mode of
    # the contents of the x-forwarded-for contents switches to
    # right-to-left, skipping trusted servers. So, the danger of
    # obtaining spoofed addresses can be reduced.
    #
    ns_param trustedservers $trustedservers
    #
    # Optionally, non-public entries in the content of x-forwarded-for
    # can be ignored. These are not useful for e.g. geo-location
    # analysis.
    #
    #ns_param skipnonpublic  false
}

ns_section ns/sendmail {
    #
    # Configure the legacy ns_sendmail command.
    #
    ns_param     smtphost            "localhost"
    ns_param     smtpport            25
    ns_param     smtptimeout         60
    ns_param     smtplogmode         false
    ns_param     smtpmsgid           false
    ns_param     smtpmsgidhostname   ""
    ns_param     smtpencodingmode    false
    ns_param     smtpencoding        "utf-8"
    ns_param     smtpauthmode        ""
    ns_param     smtpauthuser        ""
    ns_param     smtpauthpassword    ""

    # Optional STARTTLS support, when the external Tcl package "tls" is
    # installed and loadable.
    #
    # ns_param smtpusestarttls false
    # ns_param smtpcertfile    ""
    # ns_param smtpcafile      ""
    # ns_param smtpcadir       ""
}
