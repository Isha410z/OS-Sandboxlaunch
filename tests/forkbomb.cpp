#include <iostream>
#include <unistd.h>
#include <sys/wait.h>

using namespace std;

int main() {
    const int MAX = 30;   // safety cap: never creates more than 30
    int created = 0, failed = 0;

    for (int i = 0; i < MAX; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            failed++;
        } else if (pid == 0) {
            sleep(3);
            _exit(0);
        } else {
            created++;
        }
    }

    cout << "forkbomb: created " << created << " children, "
         << failed << " fork calls failed" << endl;

    while (wait(NULL) > 0) {
    }
    return 0;
}
