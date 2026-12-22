#!/usr/bin/env bash
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

# Usage: bash tests/test-tls-recv-log.sh /path/to/installed/naviserver [port]
# Linux only. For a custom OpenSSL build, set OPENSSL and OPENSSL_CFLAGS.
set -euo pipefail

if [[ $(uname -s) != Linux ]]; then
    echo "SKIP: this test uses Linux LD_PRELOAD"
    exit 77
fi

export LC_ALL=C
export NS_TEST_TLS_HOME=${1:?supply an installed NaviServer home}
export NS_TEST_TLS_PORT=${2:-18443}
testdir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tmp=$(mktemp -d)
export NS_TEST_TLS_DIR=$tmp
pid=

stop() {
    if [[ -n $pid ]]; then
        kill -TERM "$pid" 2>/dev/null || true
        wait "$pid" || true
        pid=
    fi
}

trap 'stop; rm -rf -- "$tmp"' EXIT
trap 'exit 1' HUP INT TERM

"${OPENSSL:-openssl}" req -config /dev/null -new -x509 -newkey rsa:2048 -nodes -days 1 \
    -subj /CN=localhost -out "$tmp/cert.pem" -keyout "$tmp/key.pem" \
    >"$tmp/cert.log" 2>&1 || { cat "$tmp/cert.log"; exit 1; }
read -r -a flags <<< "${OPENSSL_CFLAGS:-$(pkg-config --cflags openssl)}"
"${CC:-cc}" -std=c11 -Wall -Wextra -shared -fPIC "${flags[@]}" \
    "$testdir/tls-recv-log-fault.c" -ldl -o "$tmp/fault.so"

mkdir "$tmp/pages" "$tmp/tcl"
cat >"$tmp/server.tcl" <<'TCL'
set dir $env(NS_TEST_TLS_DIR)
ns_section ns/parameters {
    ns_param home $env(NS_TEST_TLS_HOME)
    ns_param systemlog $dir/server.log
    ns_param pidfile $dir/server.pid
    ns_param shutdowntimeout 3s
}
ns_section ns/servers {ns_param test test}
ns_section ns/server/test/fastpath {ns_param pagedir $dir/pages}
ns_section ns/server/test/tcl {ns_param library $dir/tcl}
ns_section ns/modules {ns_param https nsssl}
ns_section ns/module/https {
    ns_param address 127.0.0.1
    ns_param port $env(NS_TEST_TLS_PORT)
    ns_param certificate $dir/cert.pem
    ns_param key $dir/key.pem
    ns_param deferaccept false
}
TCL

run_case() {
    local mode=$1 expected=$2 log=$tmp/$1.log attempt
    NS_TEST_TLS_RECV_MODE=$mode LD_PRELOAD="$tmp/fault.so${LD_PRELOAD:+:$LD_PRELOAD}" \
        "$NS_TEST_TLS_HOME/bin/nsd" -f -t "$tmp/server.tcl" >"$log" 2>&1 &
    pid=$!

    for ((attempt=0; attempt<100; attempt++)); do
        if grep -q 'nsmain: .* running' "$log"; then
            break
        fi
        if ! kill -0 "$pid" 2>/dev/null; then
            break
        fi
        sleep 0.05
    done

    if ! grep -q 'nsmain: .* running' "$log" ||
       ! bash -c '
           exec 3<>"/dev/tcp/127.0.0.1/$1" || exit 1
           if [[ $2 == poll ]]; then
               printf x >&3 || exit 1
           fi
           IFS= read -r -t 4 -u 3 reply 2>/dev/null
           [[ $? == 1 && -z $reply ]]
       ' bash "$NS_TEST_TLS_PORT" "$mode"; then
        stop
        echo "FAIL: $mode: server did not close the failed connection"
        cat "$log"
        return 1
    fi

    stop
    if [[ $(grep -c "^TLS recv fixture: EIO on read $expected$" "$log") != 1 ||
          $(grep -c 'TLS socket peer 127\.0\.0\.1 .*SSL_read(.*OpenSSL errorCode:' "$log") != 1 ]] ||
       grep -q 'sockread returned unexpected result SOCK_READERROR' "$log"; then
        echo "FAIL: $mode: expected one TLS diagnostic and no duplicate"
        cat "$log"
        return 1
    fi
    echo "PASS: $mode"
}

status=0
run_case read-ahead 1 || status=1
run_case poll 2 || status=1
exit "$status"
