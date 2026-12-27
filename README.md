# SandboxLaunch

A command-line sandbox for Linux, written in C++. It runs an untrusted or
unreliable program with strict limits and tells you exactly why it stopped.

**Author:** Isha Zahid (2024-cs-063, Morning-A)
**Course:** Operating Systems (Lab project)

## The problem

Programs from untrusted sources (cracked software, random scripts, a friend's
code with a bug) run with all the power of your user. They can use all your
memory, keep the CPU at 100%, create endless processes, fill the disk or use
the network. SandboxLaunch puts the program in a cage with limits you choose.

## Features

- Time limit (real time) and CPU time limit
- Virtual memory limit and real memory limit (checked by a monitor thread)
- Limit on the number of processes and on file size
- Network isolation with a Linux network namespace
- The program never runs as root, even when started with `sudo`
- Stops the program and everything it started (process group), also on Ctrl+C
- Clear final report and one log line per run

## Requirements

- Ubuntu Linux
- `g++`, `make` (`sudo apt install build-essential`)

## Build

```bash
make
```

## Usage

```bash
./sandbox [options] <program> [arguments...]
```

| Option | Meaning |
|---|---|
| `--time N` | Real-time limit in seconds |
| `--cpu N` | CPU time limit in seconds |
| `--mem N` | Virtual memory limit in MB (allocations fail) |
| `--rss N` | Real memory limit in MB (monitor thread kills the program) |
| `--procs N` | Maximum processes for your user (`1` = no new processes) |
| `--fsize N` | Maximum size of any written file in MB |
| `--live` | Print a status line every second |
| `--no-net` | No network access (run with `sudo`) |
| `--log FILE` | Write the log to FILE (default `logs/sandbox.log`) |
| `--no-log` | Do not write a log line for this run |
| `--` | End of options |

## Examples

```bash
./sandbox --time 5 ./tests/loop                  # stop an infinite loop after 5 s
./sandbox --rss 50 ./tests/memhog                # stop a program that uses over 50 MB
./sandbox --procs 1 ./tests/forkbomb             # forbid new processes
sudo ./sandbox --no-net curl http://127.0.0.1    # no network at all
```

Example report:

```
================ SANDBOX REPORT ================
 Program:      ./tests/loop
 Result:       TIME LIMIT EXCEEDED
 Details:      killed after 5 seconds
 Run time:     5.00 seconds
 CPU time:     4.99 s user, 0.00 s system
 Peak memory:  1.25 MB (kernel), 1.30 MB (monitor, 48 readings)
 Limits:       time=5s
 Log file:     logs/sandbox.log
================================================
```

## How it works

1. The sandbox creates a pipe and calls `fork()`.
2. The child calls `setsid()`, creates a network namespace (`unshare`) if
   requested, drops root privileges, sets resource limits with `setrlimit()`
   and becomes the program with `execvp()`. If a step fails, it reports the
   error through the pipe.
3. The parent starts a monitor thread (reads `/proc`, protected by a mutex)
   and an alarm for the time limit, then waits with `wait4()`.
4. After the program ends, leftovers are stopped, the result is decided, one
   line is added to the log and the report is printed.

## Tests

```bash
./tests/run_tests.sh
```

Runs all automatic tests and prints PASS or FAIL for each. Some tests use
`sudo` (the script asks for your password).

## Project structure

```
src/main.cpp          the sandbox
tests/loop.cpp        infinite loop (safe test program)
tests/memhog.cpp      memory hog, capped at 2 GB
tests/forkbomb.cpp    creates up to 30 children
tests/filewriter.cpp  writes up to 50 MB
tests/run_tests.sh    automatic tests
tests/demo.sh         step-by-step live demo
logs/                 log files (not uploaded to GitHub)
```

## Limitations

- No file system isolation and no system call filtering
- Network isolation needs `sudo`
- Memory limits are per process
- The monitor samples every 0.1 s and can miss very short memory spikes

This is a learning project and not a replacement for containers or virtual
machines when strong security is needed.
