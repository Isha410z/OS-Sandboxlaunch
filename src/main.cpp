#include <iostream>
#include <iomanip>
#include <string>
#include <fstream>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <ctime>
#include <cerrno>
#include <pthread.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/resource.h>

using namespace std;

// ---------- Shared data (used by the main thread AND the monitor thread) ----------

struct MonitorData {
    pthread_mutex_t lock;   // protects every field below
    pid_t pid;              // the sandboxed program
    bool running;           // main thread sets this to false when the program ends
    bool live;              // print a status line every second
    long rss_limit_kb;      // 0 = no limit
    long cur_rss_kb;        // latest memory reading
    long peak_rss_kb;       // highest memory reading seen
    double cpu_seconds;     // latest CPU time of the program
    int samples;            // how many readings were taken
    bool rss_exceeded;      // true if the monitor killed the program
};

MonitorData mon;

// ---------- Signal handling for the time limit (same as Phase 2) ----------

pid_t child_pid = 0;
volatile sig_atomic_t timed_out = 0;

void on_alarm(int sig) {
    (void)sig;
    timed_out = 1;
    if (child_pid > 0) {
        kill(child_pid, SIGKILL);
    }
}

// ---------- Reading information from /proc ----------

// Reads the "VmRSS:" line of /proc/<pid>/status (real memory in KB)
bool read_rss_kb(pid_t pid, long &rss_kb) {
    string path = "/proc/" + to_string(pid) + "/status";
    ifstream f(path.c_str());
    if (!f) {
        return false;
    }
    string line;
    while (getline(f, line)) {
        if (line.compare(0, 6, "VmRSS:") == 0) {
            rss_kb = atol(line.c_str() + 6);
            return true;
        }
    }
    return false;
}

// Reads user + system CPU time from /proc/<pid>/stat
bool read_cpu_seconds(pid_t pid, double &seconds) {
    string path = "/proc/" + to_string(pid) + "/stat";
    ifstream f(path.c_str());
    if (!f) {
        return false;
    }
    string line;
    getline(f, line);

    // The program name is inside (...) and may contain spaces,
    // so we start reading after the LAST ')'
    size_t pos = line.rfind(')');
    if (pos == string::npos) {
        return false;
    }
    unsigned long utime = 0, stime = 0;
    int n = sscanf(line.c_str() + pos + 1,
                   " %*c %*d %*d %*d %*d %*d %*lu %*lu %*lu %*lu %*lu %lu %lu",
                   &utime, &stime);
    if (n != 2) {
        return false;
    }
    seconds = (double)(utime + stime) / sysconf(_SC_CLK_TCK);
    return true;
}

// ---------- The monitor thread ----------

void *monitor_thread(void *arg) {
    (void)arg;

    // Do not let SIGALRM interrupt this thread. The main thread handles it.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGALRM);
    pthread_sigmask(SIG_BLOCK, &set, NULL);

    int tick = 0;
    while (true) {
        // Is the program still running?
        pthread_mutex_lock(&mon.lock);
        bool running = mon.running;
        pthread_mutex_unlock(&mon.lock);
        if (!running) {
            break;
        }

        long rss = 0;
        double cpu = 0;
        bool got_rss = read_rss_kb(mon.pid, rss);
        bool got_cpu = read_cpu_seconds(mon.pid, cpu);

        if (got_rss && got_cpu) {
            // Critical section: update the shared data
            pthread_mutex_lock(&mon.lock);
            mon.cur_rss_kb = rss;
            if (rss > mon.peak_rss_kb) {
                mon.peak_rss_kb = rss;
            }
            mon.cpu_seconds = cpu;
            mon.samples++;

            // Enforce the real-memory limit
            if (mon.running && mon.rss_limit_kb > 0 &&
                rss > mon.rss_limit_kb && !mon.rss_exceeded) {
                mon.rss_exceeded = true;
                kill(mon.pid, SIGKILL);
            }
            pthread_mutex_unlock(&mon.lock);

            // Live status line, once per second (10 readings)
            if (mon.live && tick % 10 == 0) {
                printf("[MONITOR] memory %.1f MB, CPU time %.2f s\n",
                       rss / 1024.0, cpu);
                fflush(stdout);
            }
        }

        usleep(100000);   // wait 0.1 seconds
        tick++;
    }
    return NULL;
}

// ---------- Helper functions from Phase 3 ----------

void print_usage(const char *name) {
    cerr << "Usage: " << name << " [options] <program> [arguments...]" << endl;
    cerr << "Options:" << endl;
    cerr << "  --time  SECONDS  real-time (wall clock) limit" << endl;
    cerr << "  --cpu   SECONDS  CPU time limit" << endl;
    cerr << "  --mem   MB       virtual memory limit (malloc fails)" << endl;
    cerr << "  --rss   MB       real memory limit (monitor kills the program)" << endl;
    cerr << "  --procs N        max processes for your user (1 = no new processes)" << endl;
    cerr << "  --fsize MB       max size of any file the program writes" << endl;
    cerr << "  --live           show a live status line every second" << endl;
}

bool parse_number(const char *text, long &value) {
    char *end = NULL;
    errno = 0;
    value = strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value <= 0) {
        return false;
    }
    return true;
}

bool set_limit(int resource, rlim_t soft, rlim_t hard, const char *name) {
    struct rlimit rl;
    rl.rlim_cur = soft;
    rl.rlim_max = hard;
    if (setrlimit(resource, &rl) != 0) {
        cerr << "sandbox: cannot set " << name << " limit: "
             << strerror(errno) << endl;
        return false;
    }
    return true;
}

// ---------- main ----------

int main(int argc, char *argv[]) {
    long time_limit = 0, cpu_limit = 0, mem_limit = 0, rss_limit = 0;
    long proc_limit = 0, fsize_limit = 0;   // 0 means "no limit"
    bool live = false;

    // 1. Read the options (they must come before the program name)
    int i = 1;
    while (i < argc && strncmp(argv[i], "--", 2) == 0) {
        if (strcmp(argv[i], "--live") == 0) {   // this option has no number
            live = true;
            i += 1;
            continue;
        }
        if (i + 1 >= argc) {
            print_usage(argv[0]);
            return 1;
        }
        long value;
        if (!parse_number(argv[i + 1], value)) {
            cerr << "sandbox: " << argv[i]
                 << " needs a positive whole number" << endl;
            return 1;
        }
        if (strcmp(argv[i], "--time") == 0)        time_limit = value;
        else if (strcmp(argv[i], "--cpu") == 0)    cpu_limit = value;
        else if (strcmp(argv[i], "--mem") == 0)    mem_limit = value;
        else if (strcmp(argv[i], "--rss") == 0)    rss_limit = value;
        else if (strcmp(argv[i], "--procs") == 0)  proc_limit = value;
        else if (strcmp(argv[i], "--fsize") == 0)  fsize_limit = value;
        else {
            cerr << "sandbox: unknown option " << argv[i] << endl;
            print_usage(argv[0]);
            return 1;
        }
        i += 2;
    }

    int prog_index = i;
    if (prog_index >= argc) {
        print_usage(argv[0]);
        return 1;
    }

    // 2. Install the handler for SIGALRM
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGALRM, &sa, NULL);

    // 3. Create the child process
    pid_t pid = fork();

    if (pid < 0) {
        perror("sandbox: fork failed");
        return 1;
    }

    // 4. Child: build the cage, then become the target program
    if (pid == 0) {
        set_limit(RLIMIT_CORE, 0, 0, "core dump");

        if (cpu_limit > 0 &&
            !set_limit(RLIMIT_CPU, cpu_limit, cpu_limit + 1, "CPU")) {
            _exit(126);
        }
        if (mem_limit > 0) {
            rlim_t bytes = (rlim_t)mem_limit * 1024 * 1024;
            if (!set_limit(RLIMIT_AS, bytes, bytes, "memory")) {
                _exit(126);
            }
        }
        if (proc_limit > 0 &&
            !set_limit(RLIMIT_NPROC, proc_limit, proc_limit, "process")) {
            _exit(126);
        }
        if (fsize_limit > 0) {
            rlim_t bytes = (rlim_t)fsize_limit * 1024 * 1024;
            if (!set_limit(RLIMIT_FSIZE, bytes, bytes, "file size")) {
                _exit(126);
            }
        }

        execvp(argv[prog_index], &argv[prog_index]);
        perror("sandbox: cannot run program");
        _exit(127);
    }

    // 5. Parent: show the rules
    child_pid = pid;
    cout << "[SANDBOX] Started process " << pid << endl;
    if (time_limit > 0)  cout << "[SANDBOX]   time limit:   " << time_limit << " s (real time)" << endl;
    if (cpu_limit > 0)   cout << "[SANDBOX]   CPU limit:    " << cpu_limit << " s" << endl;
    if (mem_limit > 0)   cout << "[SANDBOX]   virtual mem:  " << mem_limit << " MB" << endl;
    if (rss_limit > 0)   cout << "[SANDBOX]   real memory:  " << rss_limit << " MB" << endl;
    if (proc_limit > 0)  cout << "[SANDBOX]   processes:    " << proc_limit << endl;
    if (fsize_limit > 0) cout << "[SANDBOX]   file size:    " << fsize_limit << " MB" << endl;

    // 6. Parent: start the monitor thread (after fork, so the child never has it)
    pthread_mutex_init(&mon.lock, NULL);
    mon.pid = pid;
    mon.running = true;
    mon.live = live;
    mon.rss_limit_kb = rss_limit * 1024;
    mon.cur_rss_kb = 0;
    mon.peak_rss_kb = 0;
    mon.cpu_seconds = 0;
    mon.samples = 0;
    mon.rss_exceeded = false;

    pthread_t tid;
    bool monitor_started = false;
    int rc = pthread_create(&tid, NULL, monitor_thread, NULL);
    if (rc != 0) {
        cerr << "sandbox: cannot start monitor thread: " << strerror(rc) << endl;
        cerr << "sandbox: continuing without monitor" << endl;
    } else {
        monitor_started = true;
    }

    time_t start = time(NULL);
    if (time_limit > 0) {
        alarm((unsigned int)time_limit);
    }

    // 7. Parent: wait for the child
    int status = 0;
    struct rusage usage;
    memset(&usage, 0, sizeof(usage));
    pid_t result;
    do {
        result = wait4(pid, &status, 0, &usage);
    } while (result < 0 && errno == EINTR);

    if (result < 0) {
        perror("sandbox: wait4 failed");
        return 1;
    }

    alarm(0);
    time_t elapsed = time(NULL) - start;

    // 8. Stop the monitor thread and wait for it to finish
    if (monitor_started) {
        pthread_mutex_lock(&mon.lock);
        mon.running = false;
        pthread_mutex_unlock(&mon.lock);
        pthread_join(tid, NULL);
    }
    pthread_mutex_destroy(&mon.lock);

    // 9. Report how the child ended
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        cout << "[SANDBOX] Process exited normally with code " << code << endl;
        if (code != 0 && mem_limit > 0) {
            cout << "[SANDBOX] Note: if the program reported an allocation error, "
                 << "it hit the " << mem_limit << " MB virtual memory limit" << endl;
        }
    } else if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        if (mon.rss_exceeded && sig == SIGKILL) {
            cout << "[SANDBOX] MEMORY LIMIT EXCEEDED: killed by monitor "
                 << "(real memory above " << rss_limit << " MB)" << endl;
        } else if (timed_out && sig == SIGKILL) {
            cout << "[SANDBOX] TIME LIMIT EXCEEDED: killed after "
                 << time_limit << " seconds" << endl;
        } else if (sig == SIGXCPU || (sig == SIGKILL && cpu_limit > 0)) {
            cout << "[SANDBOX] CPU TIME LIMIT EXCEEDED: killed after "
                 << cpu_limit << " seconds of CPU time" << endl;
        } else if (sig == SIGXFSZ) {
            cout << "[SANDBOX] FILE SIZE LIMIT EXCEEDED: program tried to write "
                 << "a file bigger than " << fsize_limit << " MB" << endl;
        } else {
            cout << "[SANDBOX] Process was killed by signal "
                 << sig << " (" << strsignal(sig) << ")" << endl;
            if (mem_limit > 0 &&
                (sig == SIGSEGV || sig == SIGABRT || sig == SIGBUS)) {
                cout << "[SANDBOX] Note: this may be caused by the "
                     << mem_limit << " MB virtual memory limit" << endl;
            }
        }
    }

    double user_s = usage.ru_utime.tv_sec + usage.ru_utime.tv_usec / 1000000.0;
    double sys_s  = usage.ru_stime.tv_sec + usage.ru_stime.tv_usec / 1000000.0;
    double peak_mb = usage.ru_maxrss / 1024.0;

    cout << fixed << setprecision(2);
    cout << "[SANDBOX] Run time:    " << elapsed << " seconds" << endl;
    cout << "[SANDBOX] CPU time:    " << user_s << " s user, "
         << sys_s << " s system" << endl;
    cout << "[SANDBOX] Peak memory: " << peak_mb << " MB (from the kernel)" << endl;
    if (monitor_started) {
        cout << "[SANDBOX] Monitor:     " << mon.samples << " readings, highest seen "
             << mon.peak_rss_kb / 1024.0 << " MB" << endl;
    }
    return 0;
}
