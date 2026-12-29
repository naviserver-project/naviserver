# Run as an unprivileged user on a system with inetd, after building
# NaviServer and nssock:
#   tclsh tests/developer/test-inetd.tcl
package require tcltest 2
if {$::tcl_version < 8.6} {package require try}

namespace eval ::inetdTest {
    variable script [file normalize [info script]]
    variable source [file dirname [file dirname [file dirname $script]]]

    proc writeFile {path data} {
        set channel [open $path wb]
        try {puts -nonewline $channel $data} finally {close $channel}
    }

    proc contents {path} {
        if {![file exists $path]} {return {}}
        set channel [open $path rb]
        try {read $channel} finally {close $channel}
    }

    proc directory {} {
        return [exec mktemp -d /tmp/ns-inetd.XXXXXXXX]
    }

    proc config {root address port} {
        variable source
        file mkdir [file join $root pages]
        writeFile [file join $root pages inetd.txt] "inetd listener\n"
        set script {}
        foreach var {source root address port} {
            append script [list set $var [set $var]] \n
        }
        append script {
            ns_section ns/parameters {
                ns_param home $root
                ns_param tcllibrary [file join $source tcl]
                ns_param pidfile [file join $root nsd.pid]
                ns_param systemlog [file join $root server.log]
                ns_param logcolorize false
            }
            ns_section ns/servers {ns_param test test}
            ns_section ns/server/test {ns_param directory $root}
            ns_section ns/server/test/tcl {ns_param initfile [file join $source nsd init.tcl]}
            ns_section ns/server/test/fastpath {ns_param pagedir [file join $root pages]}
            ns_section ns/modules {ns_param nssock [file join $source nssock nssock.so]}
            ns_section ns/module/nssock {
                ns_param address $address
                ns_param port $port
                ns_param defaultserver test
                ns_param recvwait 5s
            }
        }
        set path [file join $root nsd.tcl]
        writeFile $path $script
        return $path
    }

    proc waitFor {condition description {milliseconds 15000}} {
        set deadline [expr {[clock milliseconds] + $milliseconds}]
        while {![uplevel 1 $condition]} {
            if {[clock milliseconds] >= $deadline} {error "timed out waiting for $description"}
            after 10
        }
    }

    proc connect {address port} {
        waitFor {expr {![catch {ns_connchan connect $address $port} channel]}} "inetd to listen on $address port $port"
        return $channel
    }

    proc httpResponse {channel} {
        set request "GET /inetd.txt HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
        if {[ns_connchan write $channel $request] != [string length $request]} {
            error "could not send the HTTP request"
        }
        set response {}
        set body "inetd listener\n"
        set deadline [expr {[clock milliseconds] + 15000}]
        while {[clock milliseconds] < $deadline} {
            append response [ns_connchan read $channel]
            set separator [string first "\r\n\r\n" $response]
            if {$separator >= 0} {
                set received [string range $response [expr {$separator + 4}] end]
                if {![regexp {^HTTP/1\.[01] 200 } $response] || [string length $received] > [string length $body]} {
                    error "unexpected HTTP response: $response"
                }
                if {$received eq $body} {return}
            }
            after 10
        }
        error "incomplete HTTP response: $response"
    }

    proc run {address scenario} {
        variable source
        set root [directory]
        set trace [file join $root inetd.log]
        set log [file join $root server.log]
        set stderr [file join $root stderr.log]
        set pidfile [file join $root nsd.pid]
        set daemon {}
        try {
            # Ask the kernel for an available port. inetd creates and owns
            # the listener that will be inherited by NaviServer.
            set probe [ns_connchan listen -bind $address 0 {apply {{channel} {return 0}}}]
            set port [dict get $probe port]
            try {
                set driverPort $port
                if {$scenario eq "unclaimed"} {
                    set other [ns_connchan listen -bind $address 0 {apply {{channel} {return 0}}}]
                    set driverPort [dict get $other port]
                    ns_connchan close [dict get $other channel]
                }
            } finally {ns_connchan close [dict get $probe channel]}

            # Use a wrapper so paths with spaces need no inetd.conf escaping.
            # exec preserves the pid that inetd supervises.
            set command {}
            foreach word [list [file join $source nsd nsd] --inetd -t [config $root $address $driverPort]] {
                lappend command "'[string map [list ' {'\''}] $word]'"
            }
            set runner [file join $root run.sh]
            set launch "#!/bin/sh\nexec [join $command { }]"
            if {$scenario ne "restart"} {append launch " 2>'$stderr'"}
            writeFile $runner "$launch\n"
            file attributes $runner -permissions 0700

            set mode [dict get {connected nowait unclaimed wait.1 restart wait} $scenario]
            set protocol [expr {$address eq "::1" ? "tcp6" : "tcp"}]
            set inetdConfig [file join $root inetd.conf]
            writeFile $inetdConfig "$address:$port stream $protocol $mode [exec id -un] $runner $runner\n"
            set daemon [exec /usr/sbin/inetd -d $inetdConfig < /dev/null > $trace 2>@1 &]

            if {$scenario eq "restart"} {
                set children {}
                for {set generation 0} {$generation < 2} {incr generation} {
                    set client [connect $address $port]
                    try {httpResponse $client} finally {ns_connchan close $client}
                    set child [string trim [contents $pidfile]]
                    if {![string is integer -strict $child] || $child <= 0} {
                        error "missing NaviServer pid"
                    }
                    lappend children $child
                    exec kill -TERM $child
                    waitFor {regexp "(^|\\n)$child reaped, status 0(\\n|$)" [contents $trace]} "clean exit of NaviServer $child"
                    waitFor {expr {[regexp -all {restored [0-9]+, fd [0-9]+} [contents $trace]] > $generation}} "inetd to restore its listener"
                }
                set adoptions [regexp -all {prebind: using inetd listener} [contents $log]]
                set descriptors [regexp -all -inline {restored [0-9]+, fd [0-9]+} [contents $trace]]
                return [list [expr {[lindex $children 0] ne [lindex $children 1]}] $adoptions \
                            [expr {[llength $descriptors] == 2 && [lindex $descriptors 0] eq [lindex $descriptors 1]}]]
            }

            set client [connect $address $port]
            try {
                waitFor {regexp {reaped, status (100|256)(\n|$)} [contents $trace]} "NaviServer to reject the descriptor"
            } finally {ns_connchan close $client}
            set diagnostic [expr {$scenario eq "connected"
                ? "is not listening" : "no configured TCP driver claimed the inetd listener"}]
            return [expr {[string first $diagnostic "[contents $stderr][contents $log]"] >= 0}]
        } on error {message options} {
            set diagnostics "$message\n[contents $trace]\n[contents $stderr]\n[contents $log]"
            dict set options -errorinfo "$diagnostics\n[dict get $options -errorinfo]"
            return -options $options $diagnostics
        } finally {
            if {$daemon ne ""} {catch {exec kill -TERM {*}$daemon}}
            set child [string trim [contents $pidfile]]
            if {[string is integer -strict $child] && $child > 0} {catch {exec kill -TERM $child}}
            file delete -force $root
        }
    }
}

if {[info commands ns_connchan] eq ""} {
    foreach name {DYLD_LIBRARY_PATH LD_LIBRARY_PATH} {
        set paths {}
        foreach dir {nsd nsthread nsdb nsproxy} {
            lappend paths [file join $::inetdTest::source $dir]
        }
        if {[info exists ::env($name)] && $::env($name) ne ""} {
            lappend paths $::env($name)
        }
        set ::env($name) [join $paths :]
    }
    set root [::inetdTest::directory]
    set log [file join $root harness.log]
    set result [file join $root result]
    set ::env(NS_INETD_TEST_RESULT) $result
    set controller {}
    try {
        set controller [open [list | [file join $::inetdTest::source nsd nsd] \
                                  -c -d -t [::inetdTest::config $root 127.0.0.1 0] \
                                  $::inetdTest::script 2> $log] r]
        chan configure $controller -blocking false
        set deadline [expr {[clock milliseconds] + 90000}]
        while {![file exists $result] && ![eof $controller] && [clock milliseconds] < $deadline} {
            puts -nonewline [read $controller]
            after 10
        }
        set failed [::inetdTest::contents $result]
        if {$failed ni {0 1}} {error "NaviServer did not report a test result"}
        puts -nonewline [read $controller]
        exec kill -TERM {*}[pid $controller]
        ::inetdTest::waitFor {read $controller; eof $controller} "the test controller to shut down"
        chan configure $controller -blocking true
        set stopped $controller
        set controller {}
        try {
            close $stopped
        } trap CHILDKILLED {message options} {
            if {[lindex [dict get $options -errorcode] 2] ne "SIGTERM"} {
                return -options $options $message
            }
        }
    } on error {message options} {
        puts stderr "$message\n[::inetdTest::contents $log]"
        set failed 1
    } finally {
        if {$controller ne ""} {
            catch {exec kill -KILL {*}[pid $controller]}
            catch {close $controller}
        }
        file delete -force $root
    }
    exit $failed
}

foreach {family address} {ipv4 127.0.0.1 ipv6 ::1} {
    ::tcltest::test inetd-$family-restart {serve HTTP before and after restart on the inherited listener} -body {
        ::inetdTest::run $address restart
    } -result {1 2 1}
}

::tcltest::test inetd-connected-socket {reject a connected socket from inetd nowait mode} -body {
    ::inetdTest::run 127.0.0.1 connected
} -result 1

::tcltest::test inetd-unclaimed-listener {reject a listener with no matching driver} -body {
    ::inetdTest::run 127.0.0.1 unclaimed
} -result 1

set failed $::tcltest::numTests(Failed)
::tcltest::cleanupTests
if {[info exists ::env(NS_INETD_TEST_RESULT)]} {
    flush stdout
    set result $::env(NS_INETD_TEST_RESULT)
    ::inetdTest::writeFile $result.tmp [expr {$failed != 0}]
    file rename $result.tmp $result
    vwait ::inetdTest::done
}
exit [expr {$failed != 0}]
