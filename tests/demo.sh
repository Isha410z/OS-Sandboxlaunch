#!/bin/bash
# Live demo for SandboxLaunch. Run from anywhere:  ./tests/demo.sh
# Each command is shown first and runs when you press Enter.

cd "$(dirname "$0")/.." || exit 1

BOLD=$(tput bold 2>/dev/null)
RESET=$(tput sgr0 2>/dev/null)

title() {
    echo
    echo "${BOLD}=== $1 ===${RESET}"
}

run() {
    echo
    echo "\$ $*"
    read -r -p "   [press Enter to run] " _
    "$@"
}

if [ ! -x ./sandbox ]; then
    echo "Please build first: make"
    exit 1
fi

echo "Starting the demo (sudo is needed for the network part)."
sudo -v

title "1. A normal program"
run ./sandbox ls

title "2. A runaway program: infinite loop, 3 second time limit"
run ./sandbox --time 3 ./tests/loop

title "3. CPU time limit: 2 seconds of CPU"
run ./sandbox --cpu 2 ./tests/loop

title "4. Memory hog: real memory limit of 50 MB (monitor thread)"
run ./sandbox --rss 50 ./tests/memhog

title "5. The same program with a virtual memory limit: allocation fails"
run ./sandbox --mem 100 ./tests/memhog

title "6. Many processes: first without a limit, then with no new processes allowed"
run ./sandbox ./tests/forkbomb
run ./sandbox --procs 1 ./tests/forkbomb

title "7. File size limit: 5 MB"
run ./sandbox --fsize 5 ./tests/filewriter
rm -f /tmp/sandbox_filetest.dat

title "8. The program starts other processes: they are stopped too"
run ./sandbox --time 2 sh -c "sleep 50 & sleep 50"
if pgrep -x sleep > /dev/null; then
    echo "A sleep process is still running!"
else
    echo "No sleep process left behind."
fi

title "9. A program that cannot be started: error reported through the pipe"
run ./sandbox notarealprogram

title "10. Network: normal run shows the real network interfaces"
run ./sandbox cat /proc/net/dev

title "11. Network: isolated run sees only the empty loopback"
run sudo ./sandbox --no-net cat /proc/net/dev

title "12. Privileges: started with sudo, but the program is NOT root"
run sudo ./sandbox whoami

title "13. The log of everything we just ran"
run tail -n 8 logs/sandbox.log

echo
echo "Demo finished."
