# -*- Tcl -*-
# Child-server runner, helpers and scenarios for async-log.test.
# Only public Tcl and NaviServer commands are used; no compiler is required.
# This file is sourced independently by each child interpreter.
if {$::tcl_version < 8.6} {package require try}

namespace eval ::asyncLogTest {
    variable sequence 0
    variable fds {}
    variable threads {}
    variable reader {}
    variable received {}
    variable probes 0
    variable reserved false

    proc contents {path} {
        if {![file exists $path]} {return {}}
        set f [open $path rb]
        try {read $f} finally {close $f}
    }

    proc writeFile {path value} {
        set f [open $path w]
        try {puts $f $value} finally {close $f}
    }

    proc waitFor {condition description {milliseconds 5000}} {
        set deadline [expr {[clock milliseconds] + $milliseconds}]
        while {![uplevel 1 $condition]} {
            if {[clock milliseconds] >= $deadline} {
                error "timed out waiting for $description"
            }
            ns_sleep 2ms
        }
    }

    proc ended {channel} {
        read $channel
        return [eof $channel]
    }

    # Each configuration needs its own process: batch settings are immutable
    # and permanent shutdown must not stop the server running Tcltest itself.
    # Intentional backpressure cases use the normal server shutdown timeout.
    # Tests of timeout behavior pass their own short deadline explicitly.
    proc run {group scenario size {minimum 0} {timeout 20s} {http false} {interval 100ms}} {
        variable sequence
        set name async-log-[pid]-[incr sequence]
        set directory [::tcltest::makeDirectory $name]
        set root [file normalize [file join [ns_config test home] ..]]
        set support [file join $root tests async-log-support.tcl]
        set log [file join $directory child.log]
        set pipe {}
        set children {}
        set port 0
        try {
            if {$http} {
                set listener [socket -server {apply {{args} {}}} -myaddr 127.0.0.1 0]
                try {set port [lindex [fconfigure $listener -sockname] end]} finally {close $listener}
            }
            set config [file join $directory config.tcl]
            set f [open $config w]
            try {
                foreach key {root directory scenario size minimum timeout port interval} {
                    puts $f [list set $key [set $key]]
                }
                puts $f {
                    ns_section async-log-test {
                        ns_param directory $directory
                        ns_param scenario $scenario
                        ns_param minimum $minimum
                        ns_param interval $interval
                        ns_param size $size
                        ns_param url http://127.0.0.1:$port
                    }
                    ns_section ns/parameters {
                        ns_param home $directory
                        ns_param tcllibrary [file join $root tcl]
                        ns_param logdir $directory
                        ns_param systemlog [file join $directory error.log]
                        ns_param pidfile [file join $directory server.pid]
                        ns_param shutdowntimeout $timeout
                        ns_param asynclogwriter true
                        ns_param asynclogwriterbatchsize $size
                        ns_param asynclogwriterflushinterval $interval
                    }
                    ns_section ns/servers {ns_param async-log-test {Async log regression}}
                    ns_section ns/server/async-log-test {
                        ns_param serverdir $directory
                        ns_param minthreads 1
                        ns_param maxthreads 1
                    }
                    ns_section ns/server/async-log-test/tcl {
                        ns_param initfile [file join $root nsd init.tcl]
                    }
                    set extension [expr {$::tcl_platform(os) eq "Darwin" ? ".so" : [info sharedlibextension]}]
                    ns_section ns/server/async-log-test/modules {
                        ns_param nslog [file join $root nslog nslog$extension]
                        if {$port != 0} {ns_param nssock [file join $root nssock nssock$extension]}
                    }
                    ns_section ns/server/async-log-test/module/nslog {
                        ns_param file [file join $directory access.log]
                        ns_param rolllog false
                        ns_param maxbuffer 0
                    }
                    if {$port != 0} {
                        ns_section ns/server/async-log-test/module/nssock {
                            ns_param address 127.0.0.1
                            ns_param port $port
                        }
                    }
                }
            } finally {close $f}
            set command [file join $directory command.tcl]
            set f [open $command w]
            try {
                puts $f [list source $support]
                puts $f [list set testCommand ::asyncLogTest::$group]
                puts $f {
                    ns_logctl severity notice off
                    ns_logctl severity warning off
                    # Keep final exit behind the command thread's result when
                    # a test starts shutdown while a real write is blocked.
                    ns_atexit {
                        set path [file join [ns_config async-log-test directory] result]
                        set until [expr {[clock milliseconds]+5000}]
                        while {![file exists $path] && [clock milliseconds]<$until} {ns_sleep 2ms}
                    }
                    set code [catch {$testCommand [ns_config async-log-test scenario]} value options]
                    if {$code} {
                        ::asyncLogTest::writeFile [file join [ns_config async-log-test directory] failure] \
                            [dict get $options -errorinfo]
                    }
                    ::asyncLogTest::writeFile [file join [ns_config async-log-test directory] result] \
                        [list $code $value]
                    if {![ns_info shutdownpending]} {ns_shutdown}
                    vwait forever
                }
            } finally {close $f}
            set pipe [open [list | [ns_info nsd] -c -d -t $config $command 2> $log] r]
            set children [pid $pipe]
            fconfigure $pipe -blocking false
            waitFor [list ended $pipe] {async log child shutdown} 40000
            fconfigure $pipe -blocking true
            try {
                close $pipe
            } trap CHILDKILLED {message options} {
                if {[lindex [dict get $options -errorcode] 2] ne "SIGTERM"} {
                    return -options $options $message
                }
            } finally {
                # close() reaps pipeline children even when it reports a
                # nonzero exit status. Never signal those PIDs afterwards.
                set pipe {}
                set children {}
            }
            set result [contents [file join $directory result]]
            if {[llength $result] != 2 || [lindex $result 0] != 0} {
                error "child failed: $result\n[contents [file join $directory failure]]"
            }
            if {$scenario eq "shutdown-tail"} {
                return [list [lindex $result 1] [contents [file join $directory shutdown.log]]]
            }
            return [lindex $result 1]
        } on error {message options} {
            set diagnostics [string range "[contents $log]\n[contents [file join $directory error.log]]\n[contents [file join $directory failure]]" end-7999 end]
            dict append options -errorinfo "\nChild diagnostics:\n$diagnostics"
            return -options $options "$message\nChild diagnostics:\n$diagnostics"
        } finally {
            if {$pipe ne ""} {
                foreach child $children {catch {ns_kill -nocomplain $child 9}}
                catch {waitFor [list ended $pipe] {killed child exit} 2000}
                catch {close $pipe}
            }
            ::tcltest::removeDirectory $name
        }
    }

    # Keep lower-numbered descriptors open to exercise the sparse cache too.
    # These handles belong only to the disposable child, never the test server.
    proc openLog {path} {
        variable fds
        variable reserved
        set minimum [ns_config async-log-test minimum 0]
        if {$minimum != 0 && !$reserved} {
            while {true} {
                set fd [ns_asynclogfile open /dev/null]
                dict set fds $fd 1
                if {$fd >= $minimum} {break}
            }
            set reserved true
        }
        set fd [ns_asynclogfile open $path]
        dict set fds $fd 1
        return $fd
    }

    proc closeLog {fd} {
        variable fds
        ns_asynclogfile close $fd
        dict unset fds $fd
    }

    proc start {key script {closes {}}} {
        variable threads
        set worker {
            nsv_set asyncLogTest $key:started 1
            set code [catch {uplevel #0 $script} value options]
            nsv_set asyncLogTest $key:done 1
            return [list $code $value $options]
        }
        set handle [ns_thread create [list apply [list {key script} $worker] $key $script]]
        dict set threads $key [list $handle $closes]
    }

    proc join {key} {
        variable threads
        variable fds
        waitFor [list nsv_exists asyncLogTest $key:done] "$key thread"
        lassign [dict get $threads $key] handle closes
        dict unset threads $key
        set result [ns_thread wait $handle]
        lassign $result code value options
        if {$code == 1} {
            return -options $options "$key worker failed: $value"
        } elseif {$code != 0} {
            error "$key worker returned unexpected code $code: $value"
        }
        foreach fd $closes {dict unset fds $fd}
        return [list $code $value]
    }

    proc blockedWriter {} {
        variable reader
        variable received
        set path [file join [ns_config async-log-test directory] blocked.fifo]
        exec mkfifo $path
        set reader [open $path {RDONLY NONBLOCK}]
        fconfigure $reader -translation binary -blocking false
        # Reserve low descriptors using ordinary files, before opening a FIFO
        # which cannot be opened for writing without an attached reader.
        set minimum [ns_config async-log-test minimum 0]
        if {$minimum != 0} {
            set reserve [openLog /dev/null]
        }
        set fd [openLog $path]
        set received {}
        ns_asynclogfile write -binary -sanitize 0 $fd [string repeat x 4194304]
        waitFor {
            append received [read $reader 4096]
            expr {[string length $received]>0}
        } {consumer entering the FIFO write}
        return $fd
    }

    # Drain every available chunk immediately. Sleeping after each successful
    # read makes a small-capacity FIFO artificially slow and can expire the
    # writer's drain timeout even though it is making steady progress.
    proc drainChannel {channel length dataName {milliseconds 10000}} {
        upvar 1 $dataName data
        if {![info exists data]} {set data {}}
        set deadline [expr {[clock milliseconds]+$milliseconds}]
        while {[string length $data]<$length} {
            set remaining [expr {$length-[string length $data]}]
            set chunk [read $channel [expr {min(4096,$remaining)}]]
            if {$chunk ne ""} {
                append data $chunk
            } elseif {[eof $channel]} {
                error "unexpected FIFO EOF after [string length $data] of $length bytes"
            } else {
                ns_sleep 1ms
            }
            if {[clock milliseconds]>=$deadline && [string length $data]<$length} {
                error "timed out reading FIFO: [string length $data] of $length bytes"
            }
        }
        return $data
    }

    proc drain {length} {
        variable reader
        variable received
        return [drainChannel $reader $length received]
    }

    # A fresh destination writes synchronously only after admission stops.
    # Each probe has a distinct fd so a probe queued before the pause cannot
    # make the next probe wait behind the deliberately blocked consumer.
    proc waitStopped {} {
        variable probes
        set directory [ns_config async-log-test directory]
        set until [expr {[clock milliseconds]+2000}]
        while {[clock milliseconds]<$until} {
            set path [file join $directory probe-[incr probes]]
            set fd [openLog $path]
            ns_asynclogfile write -sanitize 0 $fd probe
            if {[contents $path] eq "probe"} {return}
            ns_sleep 2ms
        }
        error "writer admission did not stop"
    }

    proc cleanupChild {} {
        variable reader
        variable fds
        variable threads
        if {$reader ne ""} {catch {drain 4194304}}
        foreach key [dict keys $threads] {catch {join $key}}
        foreach fd [dict keys $fds] {catch {closeLog $fd}}
        if {$reader ne ""} {catch {close $reader};set reader {}}
    }
    proc detached {scenario} {
        waitFor {
            set row [lsearch -inline -index 0 -glob [ns_info threads] -asynclogwriter*-]
            expr {[llength $row] > 0}
        } {async writer startup}
        return [lindex $row 3]
    }

    # Batch contents, visibility, descriptor reuse and native thread exit.
    proc batching {scenario} {
        set directory [ns_config async-log-test directory]
        try {
            switch -- $scenario {
                order {
                    set a [::asyncLogTest::openLog [file join $directory a.log]]
                    set b [::asyncLogTest::openLog [file join $directory b.log]]
                    set expectedA {}
                    set expectedB {}
                    foreach {destination data} [list $a ab $a cd $b "X\x00\n" \
                                                    $a [string repeat z 131073] $b tail $a last] {
                        ns_asynclogfile write -binary -sanitize 0 $destination $data
                        if {$destination == $a} {append expectedA $data} else {append expectedB $data}
                    }
                    ::asyncLogTest::closeLog $a
                    ::asyncLogTest::closeLog $b
                    set result [list [expr {[::asyncLogTest::contents [file join $directory a.log]] eq $expectedA}] \
                                     [expr {[::asyncLogTest::contents [file join $directory b.log]] eq $expectedB}]]
                }
                idle {
                    set path [file join $directory idle.log]
                    set fd [::asyncLogTest::openLog $path]
                    ns_sleep 300ms
                    set start [clock milliseconds]
                    ns_asynclogfile write -sanitize 0 $fd idle-tail
                    ::asyncLogTest::waitFor {expr {[file size $path]>0}} {idle flush} 2000
                    set elapsed [expr {[clock milliseconds]-$start}]
                    set result [list [expr {[::asyncLogTest::contents $path] eq "idle-tail"}] \
                                     [expr {$elapsed<2000}]]
                }
                continuous {
                    set path [file join $directory continuous.log]
                    set fd [::asyncLogTest::openLog $path]
                    ::asyncLogTest::start producer [list apply {{fd} {
                        for {set i 0} {$i<200} {incr i} {
                            ns_asynclogfile write -sanitize 0 $fd x
                            ns_sleep 5ms
                        }
                    }} $fd]
                    ::asyncLogTest::waitFor {expr {[file size $path]>0}} {flush during continuous arrivals} 750
                    set beforeEnd [expr {![nsv_exists asyncLogTest producer:done]}]
                    set joined [::asyncLogTest::join producer]
                    ::asyncLogTest::closeLog $fd
                    set result [list $beforeEnd [expr {[lindex $joined 0]==0}] \
                                     [expr {[::asyncLogTest::contents $path] eq [string repeat x 200]}]]
                }
                reuse {
                    set reused 0
                    set correct 1
                    set previous -1
                    for {set i 0} {$i<32} {incr i} {
                        set path [file join $directory reuse-$i.log]
                        set fd [::asyncLogTest::openLog $path]
                        if {$fd==$previous} {incr reused}
                        ns_asynclogfile write -sanitize 0 $fd before-$i
                        ns_asynclogfile write -sanitize 0 $fd /after-$i
                        ::asyncLogTest::closeLog $fd
                        if {[::asyncLogTest::contents $path] ne "before-$i/after-$i"} {set correct 0}
                        set previous $fd
                    }
                    set result [list $correct [expr {$reused>0}]]
                }
                thread-exit {
                    set paths {}
                    set handles {}
                    for {set i 0} {$i<128} {incr i} {
                        lappend paths [file join $directory thread-$i.log]
                        lappend handles [::asyncLogTest::openLog [lindex $paths end]]
                    }
                    # Every native thread grows its private sparse cache and exits
                    # while the requests remain owned by the asynchronous consumer.
                    for {set i 0} {$i<16} {incr i} {
                        ::asyncLogTest::start writer-$i [list apply {{fds number} {
                            foreach fd $fds {ns_asynclogfile write -sanitize 0 $fd "$number\n"}
                        }} $handles $i]
                        set joined [::asyncLogTest::join writer-$i]
                        if {[lindex $joined 0]} {error $joined}
                    }
                    set expected {}
                    for {set i 0} {$i<16} {incr i} {append expected "$i\n"}
                    set correct 1
                    foreach fd $handles path $paths {
                        ::asyncLogTest::closeLog $fd
                        if {[::asyncLogTest::contents $path] ne $expected} {set correct 0}
                    }
                    set result $correct
                }
                enqueue-locks {
                    set handles {}
                    for {set i 0} {$i<128} {incr i} {lappend handles [::asyncLogTest::openLog /dev/null]}
                    set result {}
                    for {set pass 0} {$pass<2} {incr pass} {
                        foreach row [ns_info locks] {
                            if {[string match *async-writer:queue [lindex $row 0]]} {set before [lindex $row 3]}
                        }
                        foreach fd $handles {ns_asynclogfile write -sanitize 0 $fd x}
                        foreach row [ns_info locks] {
                            if {[string match *async-writer:queue [lindex $row 0]]} {set after [lindex $row 3]}
                        }
                        lappend result [expr {$after-$before}]
                    }
                }
                shutdown-tail {
                    set fd [::asyncLogTest::openLog [file join $directory shutdown.log]]
                    ns_asynclogfile write -sanitize 0 $fd "shutdown-tail\n"
                    # The parent reads this file after process exit. An explicit
                    # close here would hide a missing permanent-shutdown drain.
                    return queued
                }
                default {error "unknown batching scenario $scenario"}
            }
            return $result
        } finally {
            if {$scenario ne "shutdown-tail"} {::asyncLogTest::cleanupChild}
        }
    }

    # Blocked writes, drain ownership and synchronous fallback order.
    proc lifecycle {scenario} {
        set directory [ns_config async-log-test directory]
        if {$scenario in {completed interleaved}} {
            set target [::asyncLogTest::openLog [file join $directory target.log]]
            set earlier [expr {$scenario eq "completed" ? "old" : "first"}]
            ns_asynclogfile write -sanitize 0 $target $earlier
            ::asyncLogTest::waitFor {expr {[::asyncLogTest::contents [file join $directory target.log]] eq $earlier}} \
                {earlier destination completion}
        }
        set fd [::asyncLogTest::blockedWriter]
        set payload [string repeat x 4194304]
        try {
            switch -- $scenario {
                stats {
                    # The FIFO holds the consumer while a second job queues.
                    ns_asynclogfile write -sanitize 0 $fd tail
                    set busy [ns_asynclogfile stats]
                    ::asyncLogTest::drain 4194308
                    ::asyncLogTest::closeLog $fd
                    ::asyncLogTest::waitFor {
                        set idle [ns_asynclogfile stats]
                        expr {[dict get $idle writing] == 0 && [dict get $idle queued] == 0}
                    } {async writer idle}
                    set result [list [expr {[dict get $busy writing] > 0}] \
                                     [expr {[dict get $busy queued] > 0}]]
                }
                close {
                    ::asyncLogTest::start closer [list ns_asynclogfile close $fd] [list $fd]
                    ::asyncLogTest::waitStopped
                    set waited [expr {![nsv_exists asyncLogTest closer:done]}]
                    set data [::asyncLogTest::drain 4194304]
                    set joined [::asyncLogTest::join closer]
                    set path [file join $directory victim.log]
                    set victim [::asyncLogTest::openLog $path]
                    ns_asynclogfile write -sanitize 0 $victim victim
                    ::asyncLogTest::closeLog $victim
                    set result [list $waited [expr {[lindex $joined 0]==0}] [expr {$data eq $payload}] \
                                     [expr {[::asyncLogTest::contents $path] eq "victim" && $victim==$fd}]]
                }
                timeout {
                    set failed [catch {ns_asynclogfile close $fd} message]
                    set rejected [catch {ns_asynclogfile write -sanitize 0 $fd premature}]
                    ::asyncLogTest::drain 4194304
                    ns_asynclogfile write -sanitize 0 $fd after-timeout
                    ::asyncLogTest::closeLog $fd
                    set data [::asyncLogTest::drain [expr {4194304+[string length after-timeout]}]]
                    set result [list $failed [string match {*could not drain*} $message] $rejected \
                                     [expr {$data eq "${payload}after-timeout"}]]
                }
                overlap {
                    set a [::asyncLogTest::openLog [file join $directory a.log]]
                    set b [::asyncLogTest::openLog [file join $directory b.log]]
                    ::asyncLogTest::start close-a [list ns_asynclogfile close $a] [list $a]
                    ::asyncLogTest::start close-b [list ns_asynclogfile close $b] [list $b]
                    ::asyncLogTest::waitFor {nsv_exists asyncLogTest close-a:started} {first close}
                    ::asyncLogTest::waitFor {nsv_exists asyncLogTest close-b:started} {second close}
                    ::asyncLogTest::waitStopped
                    set waited [expr {![nsv_exists asyncLogTest close-a:done] && ![nsv_exists asyncLogTest close-b:done]}]
                    ::asyncLogTest::drain 4194304
                    set a [::asyncLogTest::join close-a]
                    set b [::asyncLogTest::join close-b]
                    ns_asynclogfile write -sanitize 0 $fd resumed
                    ::asyncLogTest::closeLog $fd
                    set data [::asyncLogTest::drain 4194311]
                    set result [list $waited [expr {[lindex $a 0]==0 && [lindex $b 0]==0}] \
                                     [expr {$data eq "${payload}resumed"}]]
                }
                order - unrelated - completed - interleaved {
                    if {$scenario ni {completed interleaved}} {set target [::asyncLogTest::openLog [file join $directory target.log]]}
                    if {$scenario eq "interleaved"} {ns_asynclogfile write -sanitize 0 $target last}
                    set gate [::asyncLogTest::openLog [file join $directory gate.log]]
                    ::asyncLogTest::start closer [list ns_asynclogfile close $gate] [list $gate]
                    ::asyncLogTest::waitStopped
                    if {$scenario eq "order"} {set target $fd;set tail new-tail} else {set tail new}
                    ::asyncLogTest::start producer [list ns_asynclogfile write -sanitize 0 $target $tail]
                    ::asyncLogTest::waitFor {nsv_exists asyncLogTest producer:started} {fallback producer}
                    if {$scenario in {unrelated completed}} {
                        # Join before releasing the FIFO: there is no queued
                        # predecessor for this destination, so it must not wait.
                        set joined [::asyncLogTest::join producer]
                        set expected [expr {$scenario eq "completed" ? "oldnew" : "new"}]
                        set independent [expr {[::asyncLogTest::contents [file join $directory target.log]] eq $expected}]
                    } else {
                        ns_sleep 20ms
                        set independent [expr {![nsv_exists asyncLogTest producer:done]}]
                    }
                    ::asyncLogTest::drain 4194304
                    if {$scenario ni {unrelated completed}} {set joined [::asyncLogTest::join producer]}
                    set closed [::asyncLogTest::join closer]
                    if {$scenario eq "order"} {
                        ::asyncLogTest::closeLog $fd
                        set ordered [expr {[::asyncLogTest::drain 4194312] eq "${payload}new-tail"}]
                    } else {
                        ::asyncLogTest::closeLog $target
                        set expected [expr {$scenario eq "interleaved" ? "firstlastnew" : $scenario eq "completed" ? "oldnew" : "new"}]
                        set ordered [expr {[::asyncLogTest::contents [file join $directory target.log]] eq $expected}]
                    }
                    set result [list $independent [expr {[lindex $joined 0]==0 && [lindex $closed 0]==0}] $ordered]
                }
                released {
                    set otherPath [file join $directory other.fifo]
                    exec mkfifo $otherPath
                    set otherReader [open $otherPath {RDONLY NONBLOCK}]
                    fconfigure $otherReader -translation binary -blocking false
                    set other [::asyncLogTest::openLog $otherPath]
                    ns_asynclogfile write -binary -sanitize 0 $other $payload
                    set gate [::asyncLogTest::openLog [file join $directory gate.log]]
                    ::asyncLogTest::start closer [list ns_asynclogfile close $gate] [list $gate]
                    ::asyncLogTest::waitStopped
                    ::asyncLogTest::start producer [list ns_asynclogfile write -sanitize 0 $fd new-tail]
                    ::asyncLogTest::drain 4194304
                    set otherData {}
                    ::asyncLogTest::waitFor {
                        append otherData [read $otherReader 4096]
                        expr {[string length $otherData]>0}
                    } {later unrelated write entering the second FIFO}
                    # The second write is still blocked. Completion of this fd's
                    # own predecessor must be enough to release its fallback now.
                    set joined [::asyncLogTest::join producer]
                    set ordered [expr {[::asyncLogTest::drain 4194312] eq "${payload}new-tail"}]
                    ::asyncLogTest::drainChannel $otherReader 4194304 otherData
                    set closed [::asyncLogTest::join closer]
                    ::asyncLogTest::closeLog $other
                    close $otherReader
                    set otherReader {}
                    set result [list [expr {[lindex $joined 0]==0 && [lindex $closed 0]==0}] \
                                     $ordered [expr {$otherData eq $payload}]]
                }
                shutdown {
                    set path [file join $directory shutdown-target.log]
                    set target [::asyncLogTest::openLog $path]
                    ns_asynclogfile write -sanitize 0 $target shutdown-tail
                    ns_shutdown
                    ::asyncLogTest::waitStopped
                    ::asyncLogTest::start closer [list ns_asynclogfile close $target] [list $target]
                    ::asyncLogTest::waitFor {nsv_exists asyncLogTest closer:started} {close during shutdown}
                    ns_sleep 20ms
                    set waited [expr {![nsv_exists asyncLogTest closer:done]}]
                    ::asyncLogTest::drain 4194304
                    set joined [::asyncLogTest::join closer]
                    set result [list $waited [expr {[lindex $joined 0]==0}] \
                                     [expr {[::asyncLogTest::contents $path] eq "shutdown-tail"}]]
                }
                default {error "unknown lifecycle scenario $scenario"}
            }
            return $result
        } on error {message options} {
            ::asyncLogTest::writeFile [file join $directory failure] [dict get $options -errorinfo]
            return -options $options $message
        } finally {
            if {[info exists otherReader] && $otherReader ne ""} {
                catch {::asyncLogTest::drainChannel $otherReader 4194304 otherData 3000}
                close $otherReader
            }
            ::asyncLogTest::cleanupChild
        }
    }

    # Actual HTTP access records across every rotation API.
    proc rotation {scenario} {
        set directory [ns_config async-log-test directory]
        ns_eval -sync {ns_register_proc GET /* {ns_return 200 text/plain OK}}
        ns_sleep 600ms
        set path [ns_accesslog file]
        ns_http run -timeout 5s [ns_config async-log-test url]/pending-$scenario

        # The response can arrive before nslog runs its server trace.
        # Wait for the child's sole worker to finish the request, since
        # unrelated writes can also satisfy the global queue check below.
        ::asyncLogTest::waitFor {
            expr {[dict get [ns_server threads] idle] == 1}
        } {access log trace completion}
        ::asyncLogTest::waitFor {
            set stats [ns_asynclogfile stats]
            expr {[dict get $stats queued]>0 || [dict get $stats writing]>0}
        } {queued access record}
        set pending [expr {[file size $path]==0}]
        switch -- $scenario {
            explicit {set old [file join $directory explicit-old.log];ns_accesslog roll $old}
            ordinary {ns_accesslog rollfmt {};ns_accesslog roll;set old $path.000}
            switch {ns_accesslog file [file join $directory switched.log];set old $path}
            default {error "unknown rotation scenario $scenario"}
        }
        set victim [open [file join $directory victim.log] w]
        try {ns_sleep 600ms} finally {close $victim}
        return [list $pending \
            [expr {[string first /pending-$scenario [::asyncLogTest::contents $old]]>=0}] \
            [expr {[::asyncLogTest::contents [ns_accesslog file]] eq ""}] \
            [expr {[::asyncLogTest::contents [file join $directory victim.log]] eq ""}]]
    }

}

if {[info commands ::tcltest::testConstraint] ne ""} {
    ::tcltest::testConstraint asyncLogChild [expr {$::tcl_platform(platform) eq "unix"}]
    ::tcltest::testConstraint asyncLogFifo [expr {$::tcl_platform(platform) eq "unix" && [auto_execok mkfifo] ne ""}]
    set asyncLogLimit 0
    if {![catch {ns_rlimit files} asyncLogLimits]} {
        set asyncLogLimit [expr {[lindex $asyncLogLimits 0] eq "unlimited" || [lindex $asyncLogLimits 0]>1300}]
    }
    ::tcltest::testConstraint asyncLogSparse $asyncLogLimit
    ::tcltest::testConstraint asyncLogHttp [expr {[ns_config test listenport 0]>0}]
    unset asyncLogLimit
    unset -nocomplain asyncLogLimits
}
