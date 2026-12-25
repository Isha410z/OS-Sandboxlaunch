#include <iostream>
#include <iomanip>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <ctime>
#include <cerrno>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/resource.h>

using namespace std;

// Global variables, because the signal handler needs to see them
pid_t child_pid = 0;
volatile sig_atomic_t timed_out = 0;

// Runs automatically when SIGALRM arrives (when the alarm rings)
void on_alarm(int sig) {
    (void)sig;
    timed_out = 1;
    if (child_pid > 0) {
        kill(child_pid, SIGKILL);
    }
}

void print_usage(const char *name) {
    cerr << "Usage: " << name << " [options] <program> [arguments...]" << endl;
    cerr << "Options (each needs a positive whole number):" << endl;
    cerr << "  --time  SECONDS  real-time (wall clock) limit" << endl;
    cerr << "  --cpu   SECONDS  CPU time limit" << endl;
    cerr << "  --mem   MB       memory (address space) limit" << endl;
    cerr << "  --procs N        max processes for your user (1 = no new processes)" << endl;
    cerr << "  --fsize MB       max size of any file the program writes" << endl;
}

// Converts text like "100" to a number. Returns false if it is not valid.
bool parse_number(const char *text, long &value) {
    char *end = NULL;
    errno = 0;
    value = strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value <= 0) {
        return false;
    }
    return true;
}

// Sets one resource limit. Called in the child before execvp.
bool set_limit(int resource, rlim_t soft, rlim_t hard, const char *name) {
    struct rlimit rl;
    rl.rlim_cur = soft;   // soft limit: the one that is enforced
    rl.rlim_max = hard;   // hard limit: the ceiling
    if (setrlimit(resource, &rl) != 0) {
        cerr << "sandbox: cannot set " << name << " limit: "
             << strerror(errno) << endl;
        return false;
    }
    return true;
}

int main(int argc, char *argv[]) {
    long time_limit = 0, cpu_limit = 0, mem_limit = 0;
    long proc_limit = 0, fsize_limit = 0;   // 0 means "no limit"

    // 1. Read the options (they must come before the program name)
    int i = 1;
    while (i < argc && strncmp(argv[i], "--", 2) == 0) {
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
        else if (strcmp(argv[i], "--procs") == 0)  proc_limit = value;
        else if (strcmp(argv[i], "--fsize") == 0)  fsize_limit = value;
        else {
            cerr << "sandbox: unknown option " << argv[i] << endl;
            print_usage(argv[0]);
            return 1;
        }
        i += 2;
    }

    int prog_index = i;   // position of the program name in argv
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
        // No core dump files when the program is killed by a signal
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

    // 5. Parent: show the rules, start the alarm, wait
    child_pid = pid;
    cout << "[SANDBOX] Started process " << pid << endl;
    if (time_limit > 0)  cout << "[SANDBOX]   time limit:  " << time_limit << " s (real time)" << endl;
    if (cpu_limit > 0)   cout << "[SANDBOX]   CPU limit:   " << cpu_limit << " s" << endl;
    if (mem_limit > 0)   cout << "[SANDBOX]   memory:      " << mem_limit << " MB" << endl;
    if (proc_limit > 0)  cout << "[SANDBOX]   processes:   " << proc_limit << endl;
    if (fsize_limit > 0) cout << "[SANDBOX]   file size:   " << fsize_limit << " MB" << endl;

    time_t start = time(NULL);
    if (time_limit > 0) {
        alarm((unsigned int)time_limit);
    }

    // wait4 is like waitpid, but it also fills in resource usage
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

    alarm(0);   // cancel the alarm, the child already finished
    time_t elapsed = time(NULL) - start;

    // 6. Report how the child ended
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        cout << "[SANDBOX] Process exited normally with code " << code << endl;
        if (code != 0 && mem_limit > 0) {
            cout << "[SANDBOX] Note: if the program reported an allocation error, "
                 << "it hit the " << mem_limit << " MB memory limit" << endl;
        }
    } else if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        if (timed_out && sig == SIGKILL) {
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
                     << mem_limit << " MB memory limit" << endl;
            }
        }
    }

    double user_s = usage.ru_utime.tv_sec + usage.ru_utime.tv_usec / 1000000.0;
    double sys_s  = usage.ru_stime.tv_sec + usage.ru_stime.tv_usec / 1000000.0;
    double peak_mb = usage.ru_maxrss / 1024.0;   // ru_maxrss is in KB on Linux

    cout << fixed << setprecision(2);
    cout << "[SANDBOX] Run time:    " << elapsed << " seconds" << endl;
    cout << "[SANDBOX] CPU time:    " << user_s << " s user, "
         << sys_s << " s system" << endl;
    cout << "[SANDBOX] Peak memory: " << peak_mb << " MB" << endl;
    return 0;
}
