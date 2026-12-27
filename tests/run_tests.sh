#!/bin/bash
# Automatic tests for SandboxLaunch.
# Run with:  ./tests/run_tests.sh      (build first with: make)

cd "$(dirname "$0")/.." || exit 1

if [ ! -x ./sandbox ]; then
    echo "Please build first: make"
    exit 1
fi

LOG=/tmp/sandbox_autotest.log
rm -f "$LOG"
PASS=0
FAIL=0
ME=$(whoami)

ok()  { echo "PASS  $1"; PASS=$((PASS+1)); }
bad() { echo "FAIL  $1"; if [ -n "$2" ]; then echo "      $2"; fi; FAIL=$((FAIL+1)); }

# run_check PREFIX NAME EXPECTED_TEXT sandbox-arguments...
run_check() {
    local prefix="$1" name="$2" expect="$3"
    shift 3
    local out
    out=$(timeout 60 $prefix ./sandbox --log "$LOG" "$@" 2>&1)
    if echo "$out" | grep -q -- "$expect"; then
        ok "$name"
    else
        bad "$name" "expected to find: $expect"
        echo "$out" | head -n 12 | sed 's/^/      | /'
    fi
}
t()  { run_check ""     "$@"; }   # normal test
ts() { run_check "sudo" "$@"; }   # test through sudo

# no_process NAME EXACT_COMMAND_LINE : fails if such a process still exists
no_process() {
    sleep 0.5
    if pgrep -f "^$2\$" > /dev/null; then
        bad "$1" "a process '$2' is still running"
        pkill -f "^$2\$"
    else
        ok "$1"
    fi
}

echo "== Phase 1: launch, wait, report =="
t "normal program completes"        "COMPLETED"          ls
t "very short program"              "COMPLETED"          true
t "program exit code is reported"   "exit code 3"        sh -c "exit 3"
t "program killed by SIGKILL"       "signal 9"           sh -c 'kill -9 $$'
t "program crash (segfault)"        "signal 11"          sh -c 'kill -SEGV $$'
t "missing program"                 "SETUP FAILED"       notarealprogram
t "file that is not executable"     "Permission denied"  /etc/passwd
t "empty program name"              "SETUP FAILED"       ""

echo "== Phase 2: time limit =="
t "time limit stops an infinite loop" "TIME LIMIT EXCEEDED" --time 2 ./tests/loop
t "fast program is not stopped"       "COMPLETED"           --time 5 sleep 1

echo "== Phase 3: resource limits =="
t "CPU limit stops an infinite loop"  "CPU LIMIT EXCEEDED"       --cpu 2 ./tests/loop
t "waiting uses no CPU time"          "COMPLETED"                --cpu 2 sleep 3
t "virtual memory limit"              "EXITED WITH ERROR"        --mem 100 ./tests/memhog
t "file size limit"                   "FILE SIZE LIMIT EXCEEDED" --fsize 2 ./tests/filewriter
rm -f /tmp/sandbox_filetest.dat
t "process limit blocks forks"        "30 fork calls failed"     --procs 1 ./tests/forkbomb
t "no limit allows forks"             "created 30 children, 0 fork" ./tests/forkbomb

echo "== Phase 4: monitor thread =="
t "real memory limit"                 "MEMORY LIMIT EXCEEDED"    --rss 50 ./tests/memhog
t "live monitor prints status lines"  "MONITOR"                  --live --time 3 ./tests/loop

echo "== Phase 5: setup errors through the pipe =="
out=$( (ulimit -v 500000; ./sandbox --log "$LOG" --mem 1000 ls) 2>&1 )
if echo "$out" | grep -q "Operation not permitted"; then
    ok "cannot raise a hard limit"
else
    bad "cannot raise a hard limit" "expected: Operation not permitted"
fi

echo "== Bad input =="
t "unknown option"                "unknown option"        --foo 5 ls
t "text instead of a number"      "positive whole number" --mem abc ls
t "zero is not allowed"           "positive whole number" --mem 0 ls
t "negative number"               "positive whole number" --mem -5 ls
t "too-large number"              "positive whole number" --mem 99999999999 ls
t "option without a value"        "Usage"                 --time
t "no program given"              "Usage"                 --time 5
t "-- ends the options"           "COMPLETED"             -- ls
t "--no-net needs sudo"           "needs root"            --no-net ls

echo "== Cleanup of processes =="
t "timeout also stops grandchildren" "TIME LIMIT EXCEEDED" --time 2 sh -c "sleep 31 & sleep 31"
no_process "no leftover process after a timeout" "sleep 31"
t "leftover background process is stopped" "leftover" sh -c "sleep 32 & exit 0"
no_process "no leftover process after a normal exit" "sleep 32"

out=$(timeout -s INT 2 ./sandbox --log "$LOG" sleep 30 2>&1)
if echo "$out" | grep -q "INTERRUPTED"; then
    ok "Ctrl+C is handled (INTERRUPTED)"
else
    bad "Ctrl+C is handled (INTERRUPTED)" "expected: INTERRUPTED"
    echo "$out" | head -n 12 | sed 's/^/      | /'
fi
no_process "no leftover process after Ctrl+C" "sleep 30"

echo "== Log file =="
if grep -q 'result="TIME LIMIT EXCEEDED"' "$LOG"; then
    ok "log records the time limit result"
else
    bad "log records the time limit result"
fi
if grep -q 'result="SETUP FAILED"' "$LOG"; then
    ok "log records setup failures"
else
    bad "log records setup failures"
fi

BEFORE=$(wc -l < "$LOG")
t "--no-log run completes" "COMPLETED" --no-log ls
AFTER=$(wc -l < "$LOG")
if [ "$BEFORE" = "$AFTER" ]; then
    ok "--no-log writes nothing"
else
    bad "--no-log writes nothing" "log grew from $BEFORE to $AFTER lines"
fi

t "newline in the command" "COMPLETED" echo $'a\nFAKE LINE'
if [ "$(grep -c '^FAKE LINE' "$LOG")" = "0" ]; then
    ok "log lines cannot be forged"
else
    bad "log lines cannot be forged" "a fake line appeared in the log"
fi

LONG=$(printf 'a%.0s' $(seq 1 2000))
t "very long command" "COMPLETED" echo "$LONG"
if [ "$(awk 'length($0) > 1500 {c++} END {print c+0}' "$LOG")" = "0" ]; then
    ok "log lines stay short"
else
    bad "log lines stay short" "a log line is longer than 1500 characters"
fi

t "unwritable log is not fatal" "NOT WRITTEN" --log /root/x.log ls

echo "== Network isolation and privileges (needs sudo) =="
if sudo -v 2>/dev/null; then
    out=$(sudo ./sandbox --log "$LOG" whoami 2>&1)
    if echo "$out" | grep -qx "$ME" && ! echo "$out" | grep -qx "root"; then
        ok "program runs as you, not as root"
    else
        bad "program runs as you, not as root" "whoami should print $ME"
        echo "$out" | head -n 8 | sed 's/^/      | /'
    fi
    ts "root privileges are dropped"       "root privileges dropped" true
    ts "network is empty with --no-net"    '^1$'  --no-net sh -c "grep -c : /proc/net/dev"
    ts "process limit works under sudo"    "30 fork calls failed"  --procs 1 ./tests/forkbomb
    ts "time limit works with --no-net"    "TIME LIMIT EXCEEDED"   --no-net --time 2 ./tests/loop

    out=$(sudo env -u SUDO_UID ./sandbox ls 2>&1)
    if echo "$out" | grep -q "refusing"; then
        ok "refuses to run as root without a normal user"
    else
        bad "refuses to run as root without a normal user"
    fi

    if [ "$(stat -c %U "$LOG")" = "$ME" ]; then
        ok "log file belongs to you after sudo runs"
    else
        bad "log file belongs to you after sudo runs" "owner is $(stat -c %U "$LOG")"
    fi
else
    echo "SKIP  sudo tests (sudo is not available)"
fi

rm -f /tmp/sandbox_filetest.dat "$LOG"
echo
echo "Passed: $PASS    Failed: $FAIL"
[ "$FAIL" -eq 0 ]
