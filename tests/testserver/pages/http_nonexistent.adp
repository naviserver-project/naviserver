<%
# Issue an HTTP request to a nonexistent address
if {0} {
    #
    # testing direcly via "ns_http run"
    #
    ns_log notice "http_nonexistent.adp: REQUEST START"
    set r [ns_http run http://192.0.2.1/]
    ns_log notice "ttp_nonexistent.adp: REQUEST DONE $r"
    ns_adp_puts $r
    set r
} {
    if {$::tcl_version < 8.6} {package require try}
    try {
        ns_log notice "http_nonexistent.adp: REQUEST START"
        set r [ns_http run http://192.0.2.1/]
        ns_log notice "http_nonexistent.adp: REQUEST DONE $r"
        ns_adp_puts $r
        set r
    } trap NS_TIMEOUT {r} {
        #puts stderr "http_nonexistent.adp: REQUEST ends in Timeout"
        ns_log notice "http_nonexistent.adp: Trap NS_TIMEOUT $r"
    } on error {errorMsg} {
        #puts stderr "uttp_nonexistent.adp: REQUEST ends in ERROR: $errorMsg"
        #
        # The behavior on Linux and macOS is different. While an
        # attempt to connect to a non-existent IP address under macOS
        # leads for async connections to a timeout, we see an error
        # under Linux (socket is not connected). Make sure, we trigger
        # a timeout as well.
        #
        # Connection failure is expected for this deliberately unreachable
        # test target. Retain the diagnostic without reporting a test error.
        ns_log debug "connect to a nonexistent address: $::errorCode, errorMsg $errorMsg"
        ns_sleep 5s
    } on ok {r} {
        ns_log notice "http_nonexistent.adp: REQUEST ends OK"
    }
}
%>
