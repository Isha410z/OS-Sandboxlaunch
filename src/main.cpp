#include <iostream>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>

using namespace std;

int main(int argc, char *argv[]) {
    // 1. Check that the user gave a program to run
    if (argc < 2) {
        cerr << "Usage: " << argv[0] << " <program> [arguments...]" << endl;
        return 1;
    }

    // 2. Create the child process
    pid_t pid = fork();

    if (pid < 0) {
        perror("sandbox: fork failed");
        return 1;
    }

    // 3. This code runs ONLY in the child
    if (pid == 0) {
        execvp(argv[1], &argv[1]);

        // If execvp works, we never reach this line.
        // We only get here if it FAILED (for example, wrong program name).
        perror("sandbox: cannot run program");
        _exit(127);
    }

    // 4. This code runs ONLY in the parent
    cout << "[SANDBOX] Started process " << pid << endl;

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        perror("sandbox: waitpid failed");
        return 1;
    }

    // 5. Report how the child ended
    if (WIFEXITED(status)) {
        cout << "[SANDBOX] Process exited normally with code "
             << WEXITSTATUS(status) << endl;
    } else if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        cout << "[SANDBOX] Process was killed by signal "
             << sig << " (" << strsignal(sig) << ")" << endl;
    }

    return 0;
}
