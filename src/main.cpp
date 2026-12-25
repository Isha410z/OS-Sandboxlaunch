#include <iostream>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <ctime>
#include <cerrno>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>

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
    cerr << "Usage: " << name << " [--time SECONDS] <program> [arguments...]" << endl;
}

int main(int argc, char *argv[]) {
    int time_limit = 0;   // 0 means no time limit
    int prog_index = 1;   // position of the program name in argv

    // 1. Read the options
    if (argc >= 2 && strcmp(argv[1], "--time") == 0) {
        if (argc < 4) {
            print_usage(argv[0]);
            return 1;
        }
        time_limit = atoi(argv[2]);
        if (time_limit <= 0) {
            cerr << "sandbox: --time needs a positive number of seconds" << endl;
            return 1;
        }
        prog_index = 3;
    }

    if (argc <= prog_index) {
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

    // 4. Child: become the target program
    if (pid == 0) {
        execvp(argv[prog_index], &argv[prog_index]);
        perror("sandbox: cannot run program");
        _exit(127);
    }

    // 5. Parent: remember the child, start the alarm, wait
    child_pid = pid;
    cout << "[SANDBOX] Started process " << pid;
    if (time_limit > 0) {
        cout << " (time limit: " << time_limit << " seconds)";
    }
    cout << endl;

    time_t start = time(NULL);
    if (time_limit > 0) {
        alarm(time_limit);
    }

    int status = 0;
    pid_t result;
    do {
        result = waitpid(pid, &status, 0);
    } while (result < 0 && errno == EINTR);

    if (result < 0) {
        perror("sandbox: waitpid failed");
        return 1;
    }

    alarm(0);   // cancel the alarm, the child already finished
    time_t elapsed = time(NULL) - start;

    // 6. Report how the child ended
    if (timed_out && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) {
        cout << "[SANDBOX] TIME LIMIT EXCEEDED: killed after "
             << time_limit << " seconds" << endl;
    } else if (WIFEXITED(status)) {
        cout << "[SANDBOX] Process exited normally with code "
             << WEXITSTATUS(status) << endl;
    } else if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        cout << "[SANDBOX] Process was killed by signal "
             << sig << " (" << strsignal(sig) << ")" << endl;
    }

    cout << "[SANDBOX] Run time: " << elapsed << " seconds" << endl;
    return 0;
}
