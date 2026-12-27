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
#include <fcntl.h>
#include <sched.h>
#include <grp.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/resource.h>

using namespace std;

// ---------- Message that the child sends through the pipe ----------

struct SetupError {
    int stage;   // which setup step failed
    int err;     // the errno value of the failure
};

enum { STAGE_CPU = 1, STAGE_MEM, STAGE_PROCS, STAGE_FSIZE,
       STAGE_NET, STAGE_PRIV, STAGE_EXEC };

const char *stage_text(int stage) {
    switch (stage) {
        case STAGE_CPU:   return "set the CPU limit";
        case STAGE_MEM:   return "set the memory limit";
        case STAGE_PROCS: return "set the process limit";
        case STAGE_FSIZE: return "set the file size limit";
        case STAGE_NET:   return "isolate the network";
        case STAGE_PRIV:  return "drop root privileges";
        case STAGE_EXEC:  return "run the program";
        default:          return "complete setup";
    }
}

// Called in the child when a setup step fails: send the error, then exit
void report_and_exit(int fd, int stage, int exit_code) {
    SetupError e;
    e.stage = stage;
    e.err = errno;   // read errno first, before any other call changes it
    ssize_t ignored = write(fd, &e, sizeof(e));
    (void)ignored;
    _exit(exit_code);
}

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

// ---------- Signal handling for the time limit ----------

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

bool read_cpu_seconds(pid_t pid, double &seconds) {
    string path = "/proc/" + to_string(pid) + "/stat";
    ifstream f(path.c_str());
    if (!f) {
        return false;
    }
    string line;
    getline(f, line);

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

    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGALRM);
    pthread_sigmask(SIG_BLOCK, &set, NULL);

    int tick = 0;
    while (true) {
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
            pthread_mutex_lock(&mon.lock);
            mon.cur_rss_kb = rss;
            if (rss > mon.peak_rss_kb) {
                mon.peak_rss_kb = rss;
            }
            mon.cpu_seconds = cpu;
            mon.samples++;

            if (mon.running && mon.rss_limit_kb > 0 &&
                rss > mon.rss_limit_kb && !mon.rss_exceeded) {
                mon.rss_exceeded = true;
                kill(mon.pid, SIGKILL);
            }
            pthread_mutex_unlock(&mon.lock);

            if (mon.live && tick % 10 == 0) {
                printf("[MONITOR] memory %.1f MB, CPU time %.2f s\n",
                       rss / 1024.0, cpu);
                fflush(stdout);
            }
        }

        usleep(100000);
        tick++;
    }
    return NULL;
}

// ---------- Helper functions ----------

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
    cerr << "  --no-net         no network access (needs: sudo " << name << " ...)" << endl;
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

// Sets one resource limit. Returns false on failure (errno is kept).
bool set_limit(int resource, rlim_t soft, rlim_t hard) {
    struct rlimit rl;
    rl.rlim_cur = soft;
    rl.rlim_max = hard;
    return setrlimit(resource, &rl) == 0;
}

// ---------- main ----------

int main(int argc, char *argv[]) {
    long time_limit = 0, cpu_limit = 0, mem_limit = 0, rss_limit = 0;
    long proc_limit = 0, fsize_limit = 0;   // 0 means "no limit"
    bool live = false;
    bool no_net = false;

    // 1. Read the options (they must come before the program name)
    int i = 1;
    while (i < argc && strncmp(argv[i], "--", 2) == 0) {
        if (strcmp(argv[i], "--live") == 0) {      // options without a number
            live = true;
            i += 1;
            continue;
        }
        if (strcmp(argv[i], "--no-net") == 0) {
            no_net = true;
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

    // 2. Privileges: --no-net needs root. But the target program must
    //    NEVER run as root, so we find the normal user to switch back to.
    if (no_net && geteuid() != 0) {
        cerr << "sandbox: --no-net needs root privileges. Run it like this:" << endl;
        cerr << "         sudo " << argv[0] << " --no-net <program> ..." << endl;
        return 1;
    }

    bool must_drop = (geteuid() == 0);   // true when started through sudo
    uid_t drop_uid = 0;
    gid_t drop_gid = 0;
    if (must_drop) {
        long u = 0, g = 0;
        const char *su = getenv("SUDO_UID");
        const char *sg = getenv("SUDO_GID");
        if (su == NULL || sg == NULL ||
            !parse_number(su, u) || !parse_number(sg, g)) {
            cerr << "sandbox: running as root, but cannot find the normal user "
                 << "to switch back to." << endl;
            cerr << "sandbox: refusing to run a program as root. "
                 << "Use: sudo ./sandbox ... from your normal account." << endl;
            return 1;
        }
        drop_uid = (uid_t)u;
        drop_gid = (gid_t)g;
    }

    // 3. Install the handler for SIGALRM
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGALRM, &sa, NULL);

    // 4. Create the pipe BEFORE fork (closes automatically on a successful exec)
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) < 0) {
        perror("sandbox: pipe failed");
        return 1;
    }

    // 5. Create the child process
    pid_t pid = fork();

    if (pid < 0) {
        perror("sandbox: fork failed");
        return 1;
    }

    // 6. Child: build the cage, then become the target program.
    //    On any failure, report it through the pipe.
    if (pid == 0) {
        close(pipefd[0]);   // the child only writes

        // (a) Network isolation: must happen while we are still root
        if (no_net && unshare(CLONE_NEWNET) != 0) {
            report_and_exit(pipefd[1], STAGE_NET, 126);
        }

        // (b) Drop root: groups first, then group ID, then user ID last
        if (must_drop) {
            if (setgroups(0, NULL) != 0 ||
                setgid(drop_gid) != 0 ||
                setuid(drop_uid) != 0) {
                report_and_exit(pipefd[1], STAGE_PRIV, 126);
            }
            // Safety check: it must now be impossible to become root again
            if (setuid(0) == 0) {
                errno = EPERM;
                report_and_exit(pipefd[1], STAGE_PRIV, 126);
            }
        }

        // (c) Resource limits (now applied to a normal user)
        set_limit(RLIMIT_CORE, 0, 0);   // no core dump files

        if (cpu_limit > 0 &&
            !set_limit(RLIMIT_CPU, cpu_limit, cpu_limit + 1)) {
            report_and_exit(pipefd[1], STAGE_CPU, 126);
        }
        if (mem_limit > 0) {
            rlim_t bytes = (rlim_t)mem_limit * 1024 * 1024;
            if (!set_limit(RLIMIT_AS, bytes, bytes)) {
                report_and_exit(pipefd[1], STAGE_MEM, 126);
            }
        }
        if (proc_limit > 0 &&
            !set_limit(RLIMIT_NPROC, proc_limit, proc_limit)) {
            report_and_exit(pipefd[1], STAGE_PROCS, 126);
        }
        if (fsize_limit > 0) {
            rlim_t bytes = (rlim_t)fsize_limit * 1024 * 1024;
            if (!set_limit(RLIMIT_FSIZE, bytes, bytes)) {
                report_and_exit(pipefd[1], STAGE_FSIZE, 126);
            }
        }

        // (d) Become the target program
        execvp(argv[prog_index], &argv[prog_index]);

        // Only reached if execvp FAILED
        report_and_exit(pipefd[1], STAGE_EXEC, 127);
    }

    // 7. Parent: close its copy of the write end, then wait for the pipe result
    close(pipefd[1]);
    child_pid = pid;

    SetupError err;
    ssize_t got;
    do {
        got = read(pipefd[0], &err, sizeof(err));
    } while (got < 0 && errno == EINTR);
    close(pipefd[0]);

    if (got < 0) {
        perror("sandbox: cannot read from pipe");
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return 1;
    }
    if (got == (ssize_t)sizeof(err)) {
        waitpid(pid, NULL, 0);   // collect the child (no zombie)
        cerr << "[SANDBOX] SETUP FAILED: cannot " << stage_text(err.stage)
             << ": " << strerror(err.err) << endl;
        if (err.stage == STAGE_EXEC) {
            cerr << "[SANDBOX]   program: " << argv[prog_index] << endl;
        }
        return 1;
    }
    // got == 0 means end-of-file: execvp worked, the program is running

    // 8. Show the rules
    cout << "[SANDBOX] Started process " << pid << endl;
    if (time_limit > 0)  cout << "[SANDBOX]   time limit:   " << time_limit << " s (real time)" << endl;
    if (cpu_limit > 0)   cout << "[SANDBOX]   CPU limit:    " << cpu_limit << " s" << endl;
    if (mem_limit > 0)   cout << "[SANDBOX]   virtual mem:  " << mem_limit << " MB" << endl;
    if (rss_limit > 0)   cout << "[SANDBOX]   real memory:  " << rss_limit << " MB" << endl;
    if (proc_limit > 0)  cout << "[SANDBOX]   processes:    " << proc_limit << endl;
    if (fsize_limit > 0) cout << "[SANDBOX]   file size:    " << fsize_limit << " MB" << endl;
    if (no_net)          cout << "[SANDBOX]   network:      isolated" << endl;
    if (must_drop)       cout << "[SANDBOX]   runs as user: " << drop_uid
                              << " (root privileges dropped)" << endl;

    // 9. Start the monitor thread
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

    // 10. Wait for the child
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

    // 11. Stop the monitor thread
    if (monitor_started) {
        pthread_mutex_lock(&mon.lock);
        mon.running = false;
        pthread_mutex_unlock(&mon.lock);
        pthread_join(tid, NULL);
    }
    pthread_mutex_destroy(&mon.lock);

    // 12. Report how the child ended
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
