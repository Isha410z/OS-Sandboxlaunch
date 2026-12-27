#include <iostream>
#include <iomanip>
#include <sstream>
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
#include <pwd.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/resource.h>

using namespace std;

const string DEFAULT_LOG = "logs/sandbox.log";
const long MAX_NUMBER = 1000000000;   // largest number accepted in any option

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

// ---------- Killing and signal handling ----------

volatile pid_t child_pid = 0;
volatile sig_atomic_t timed_out = 0;
volatile sig_atomic_t interrupted = 0;   // holds the signal number if interrupted

// Kills the program AND everything it started (its whole process group).
// The program called setsid(), so its group ID is equal to its process ID.
void kill_program(pid_t pid) {
    if (pid <= 1) {
        return;   // never call kill(0) or kill(-1): that would hit other processes
    }
    kill(-pid, SIGKILL);   // the whole group
    kill(pid, SIGKILL);    // and the program itself
}

// SIGALRM: the time limit is over
void on_alarm(int sig) {
    (void)sig;
    timed_out = 1;
    kill_program(child_pid);
}

// SIGINT (Ctrl+C), SIGTERM or SIGHUP: the user wants to stop everything
void on_interrupt(int sig) {
    interrupted = sig;
    kill_program(child_pid);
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

    // Signals must be handled by the main thread, not by this one
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGALRM);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGHUP);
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
                kill_program(mon.pid);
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

// ---------- Logging ----------

// Current date and time as text, for example "2026-12-26 14:03:11"
string timestamp() {
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
    return string(buf);
}

// Name of the user with this ID (falls back to the number)
string user_name(uid_t uid) {
    struct passwd *pw = getpwuid(uid);
    if (pw != NULL) {
        return string(pw->pw_name);
    }
    return to_string((long)uid);
}

// Shortens long text and replaces control characters (such as newlines)
// so nobody can fake log lines or fill the log with huge lines
string clean(const string &s) {
    string r = s;
    if (r.size() > 500) {
        r = r.substr(0, 500) + "...";
    }
    for (size_t k = 0; k < r.size(); k++) {
        if ((unsigned char)r[k] < 32) {
            r[k] = ' ';
        }
    }
    return r;
}

// Builds one log line. exit_code is -1 and term_sig is 0 when not applicable.
string make_log_line(const string &user, const string &cmd, const string &limits,
                     const string &result, const string &detail,
                     int exit_code, int term_sig,
                     double run, double cpu, double peak_mb) {
    ostringstream out;
    out << fixed << setprecision(2);
    out << "[" << timestamp() << "] user=" << clean(user)
        << " cmd=\"" << clean(cmd) << "\""
        << " limits=\"" << clean(limits) << "\""
        << " result=\"" << clean(result) << "\""
        << " detail=\"" << clean(detail) << "\"";
    if (exit_code >= 0) out << " exit=" << exit_code; else out << " exit=-";
    if (term_sig > 0)   out << " signal=" << term_sig; else out << " signal=-";
    out << " run=" << run << "s cpu=" << cpu << "s peak=" << peak_mb << "MB" << endl;
    return out.str();
}

// Adds one line to the log file. Returns false (and sets error) on failure.
bool append_log(const string &path, const string &line,
                bool must_drop, uid_t uid, gid_t gid, string &error) {
    // Under sudo we are root. A root process must never open a path chosen
    // by the user (a symlink could point to a system file), so for the
    // duration of the write we act as the normal user.
    if (must_drop) {
        if (setegid(gid) != 0 || seteuid(uid) != 0) {
            error = strerror(errno);
            int r1 = seteuid(0);
            int r2 = setegid(0);
            (void)r1;
            (void)r2;
            return false;
        }
    }

    if (path == DEFAULT_LOG) {
        mkdir("logs", 0755);   // fine if it already exists
    }

    bool ok = false;
    // O_APPEND + one single write() keeps lines from different runs apart
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0644);
    if (fd < 0) {
        error = strerror(errno);
    } else {
        ssize_t n = write(fd, line.c_str(), line.size());
        if (n == (ssize_t)line.size()) {
            ok = true;
        } else {
            error = "write failed";
        }
        close(fd);
    }

    if (must_drop) {
        int r1 = seteuid(0);   // back to root
        int r2 = setegid(0);
        (void)r1;
        (void)r2;
    }
    return ok;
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
    cerr << "  --log FILE       write the log to FILE (default: " << DEFAULT_LOG << ")" << endl;
    cerr << "  --no-log         do not write a log line for this run" << endl;
    cerr << "  --               end of options (the program name follows)" << endl;
}

// Converts text to a number between 1 and MAX_NUMBER
bool parse_number(const char *text, long &value) {
    char *end = NULL;
    errno = 0;
    value = strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' ||
        value <= 0 || value > MAX_NUMBER) {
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
    bool use_log = true;
    string log_path = DEFAULT_LOG;

    // 1. Read the options (they must come before the program name)
    int i = 1;
    while (i < argc && strncmp(argv[i], "--", 2) == 0) {
        if (strcmp(argv[i], "--") == 0) {          // "--" ends the options
            i += 1;
            break;
        }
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
        if (strcmp(argv[i], "--no-log") == 0) {
            use_log = false;
            i += 1;
            continue;
        }
        if (strcmp(argv[i], "--log") == 0) {       // this option takes a file name
            if (i + 1 >= argc) {
                print_usage(argv[0]);
                return 1;
            }
            log_path = argv[i + 1];
            i += 2;
            continue;
        }
        if (i + 1 >= argc) {
            print_usage(argv[0]);
            return 1;
        }
        long value;
        if (!parse_number(argv[i + 1], value)) {
            cerr << "sandbox: " << argv[i] << " needs a positive whole number "
                 << "(at most " << MAX_NUMBER << ")" << endl;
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

    // 3. Text that describes this run (used in the report and the log)
    string user = user_name(must_drop ? drop_uid : getuid());

    string command;
    for (int k = prog_index; k < argc; k++) {
        if (k > prog_index) {
            command += " ";
        }
        command += argv[k];
    }

    ostringstream lim;
    if (time_limit > 0)  lim << "time=" << time_limit << "s ";
    if (cpu_limit > 0)   lim << "cpu=" << cpu_limit << "s ";
    if (mem_limit > 0)   lim << "mem=" << mem_limit << "MB ";
    if (rss_limit > 0)   lim << "rss=" << rss_limit << "MB ";
    if (proc_limit > 0)  lim << "procs=" << proc_limit << " ";
    if (fsize_limit > 0) lim << "fsize=" << fsize_limit << "MB ";
    if (no_net)          lim << "net=isolated ";
    string limits = lim.str();
    if (limits.empty()) {
        limits = "none";
    } else {
        limits.erase(limits.size() - 1);   // remove the trailing space
    }

    // 4. Install the signal handlers
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGALRM, &sa, NULL);

    struct sigaction si;
    memset(&si, 0, sizeof(si));
    si.sa_handler = on_interrupt;
    sigemptyset(&si.sa_mask);
    si.sa_flags = 0;
    sigaction(SIGINT, &si, NULL);    // Ctrl+C
    sigaction(SIGTERM, &si, NULL);   // kill <sandbox pid>
    sigaction(SIGHUP, &si, NULL);    // terminal window closed

    // 5. Create the pipe BEFORE fork (closes automatically on a successful exec)
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) < 0) {
        perror("sandbox: pipe failed");
        return 1;
    }

    // 6. Create the child process
    pid_t pid = fork();

    if (pid < 0) {
        perror("sandbox: fork failed");
        return 1;
    }

    // 7. Child: build the cage, then become the target program.
    //    On any failure, report it through the pipe.
    if (pid == 0) {
        close(pipefd[0]);   // the child only writes

        // (a) Own session and process group: the group ID becomes our process ID,
        //     so the parent can kill the program and everything it starts.
        setsid();

        // (b) Network isolation: must happen while we are still root
        if (no_net && unshare(CLONE_NEWNET) != 0) {
            report_and_exit(pipefd[1], STAGE_NET, 126);
        }

        // (c) Drop root: groups first, then group ID, then user ID last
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

        // (d) Resource limits (now applied to a normal user)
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

        // (e) Become the target program
        execvp(argv[prog_index], &argv[prog_index]);

        // Only reached if execvp FAILED
        report_and_exit(pipefd[1], STAGE_EXEC, 127);
    }

    // 8. Parent: close its copy of the write end, then wait for the pipe result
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
        kill_program(pid);
        waitpid(pid, NULL, 0);
        return 1;
    }
    if (got == (ssize_t)sizeof(err)) {
        waitpid(pid, NULL, 0);   // collect the child (no zombie)
        string why = string("cannot ") + stage_text(err.stage) + ": " + strerror(err.err);
        cerr << "[SANDBOX] SETUP FAILED: " << why << endl;
        if (err.stage == STAGE_EXEC) {
            cerr << "[SANDBOX]   program: " << argv[prog_index] << endl;
        }
        if (use_log) {
            string log_error;
            string line = make_log_line(user, command, limits, "SETUP FAILED", why,
                                        -1, 0, 0, 0, 0);
            if (!append_log(log_path, line, must_drop, drop_uid, drop_gid, log_error)) {
                cerr << "[SANDBOX] could not write log: " << log_error << endl;
            }
        }
        return 1;
    }
    // got == 0 means end-of-file: execvp worked, the program is running

    // 9. Show the rules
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

    // 10. Start the monitor thread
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

    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    if (time_limit > 0) {
        alarm((unsigned int)time_limit);
    }

    // 11. Wait for the child
    int status = 0;
    struct rusage usage;
    memset(&usage, 0, sizeof(usage));
    pid_t result_pid;
    do {
        result_pid = wait4(pid, &status, 0, &usage);
    } while (result_pid < 0 && errno == EINTR);

    if (result_pid < 0) {
        perror("sandbox: wait4 failed");
        return 1;
    }

    alarm(0);
    gettimeofday(&t1, NULL);
    double elapsed = (t1.tv_sec - t0.tv_sec) + (t1.tv_usec - t0.tv_usec) / 1000000.0;

    // Stop anything the program left behind. kill() succeeds only if at least
    // one process was still in the group.
    bool leftovers = (kill(-pid, SIGKILL) == 0);

    // 12. Stop the monitor thread
    if (monitor_started) {
        pthread_mutex_lock(&mon.lock);
        mon.running = false;
        pthread_mutex_unlock(&mon.lock);
        pthread_join(tid, NULL);
    }
    pthread_mutex_destroy(&mon.lock);

    // 13. Decide the verdict
    string result = "UNKNOWN";
    string detail = "";
    int exit_code = -1;
    int term_sig = 0;

    if (WIFEXITED(status)) {
        exit_code = WEXITSTATUS(status);
        if (exit_code == 0) {
            result = "COMPLETED";
            detail = "exited normally with code 0";
        } else {
            result = "EXITED WITH ERROR";
            detail = "exit code " + to_string(exit_code);
            if (mem_limit > 0) {
                detail += " (if it reported an allocation error, it hit the "
                          + to_string(mem_limit) + " MB virtual memory limit)";
            }
        }
    } else if (WIFSIGNALED(status)) {
        term_sig = WTERMSIG(status);
        if (interrupted != 0 && term_sig == SIGKILL) {
            result = "INTERRUPTED";
            detail = string("the sandbox received ") + strsignal(interrupted)
                     + ", the program was stopped";
        } else if (mon.rss_exceeded && term_sig == SIGKILL) {
            result = "MEMORY LIMIT EXCEEDED";
            detail = "real memory went above " + to_string(rss_limit)
                     + " MB, killed by the monitor";
        } else if (timed_out && term_sig == SIGKILL) {
            result = "TIME LIMIT EXCEEDED";
            detail = "killed after " + to_string(time_limit) + " seconds";
        } else if (term_sig == SIGXCPU || (term_sig == SIGKILL && cpu_limit > 0)) {
            result = "CPU LIMIT EXCEEDED";
            detail = "killed after " + to_string(cpu_limit) + " seconds of CPU time";
        } else if (term_sig == SIGXFSZ) {
            result = "FILE SIZE LIMIT EXCEEDED";
            detail = "tried to write a file bigger than "
                     + to_string(fsize_limit) + " MB";
        } else {
            result = "KILLED BY SIGNAL";
            detail = "signal " + to_string(term_sig) + " ("
                     + strsignal(term_sig) + ")";
            if (mem_limit > 0 &&
                (term_sig == SIGSEGV || term_sig == SIGABRT || term_sig == SIGBUS)) {
                detail += ", may be caused by the " + to_string(mem_limit)
                          + " MB virtual memory limit";
            }
        }
    }
    if (leftovers) {
        detail += "; leftover child processes were stopped";
    }

    double user_s = usage.ru_utime.tv_sec + usage.ru_utime.tv_usec / 1000000.0;
    double sys_s  = usage.ru_stime.tv_sec + usage.ru_stime.tv_usec / 1000000.0;
    double peak_mb = usage.ru_maxrss / 1024.0;

    // 14. Write the log line
    bool logged = false;
    string log_error;
    if (use_log) {
        string line = make_log_line(user, command, limits, result, detail,
                                    exit_code, term_sig,
                                    elapsed, user_s + sys_s, peak_mb);
        logged = append_log(log_path, line, must_drop, drop_uid, drop_gid, log_error);
    }

    // 15. Print the final report
    cout << fixed << setprecision(2);
    cout << endl;
    cout << "================ SANDBOX REPORT ================" << endl;
    cout << " Program:      " << command << endl;
    cout << " Result:       " << result << endl;
    cout << " Details:      " << detail << endl;
    cout << " Run time:     " << elapsed << " seconds" << endl;
    cout << " CPU time:     " << user_s << " s user, " << sys_s << " s system" << endl;
    cout << " Peak memory:  " << peak_mb << " MB (kernel)";
    if (monitor_started) {
        cout << ", " << mon.peak_rss_kb / 1024.0 << " MB (monitor, "
             << mon.samples << " readings)";
    }
    cout << endl;
    cout << " Limits:       " << limits << endl;
    if (use_log) {
        if (logged) {
            cout << " Log file:     " << log_path << endl;
        } else {
            cout << " Log file:     NOT WRITTEN (" << log_error << ")" << endl;
        }
    }
    cout << "================================================" << endl;
    return 0;
}
