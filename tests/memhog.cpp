#include <iostream>
#include <cstring>
#include <cstdlib>
#include <unistd.h>
using namespace std;
int main() {
    const int MB = 1024 * 1024;
    int total = 0;
    while (total < 2048) {
        char *p = (char *)malloc(10 * MB);
        if (p == NULL) {
            cout << "memhog: malloc failed at " << total << " MB" << endl;
            return 1;
        }
        memset(p, 1, 10 * MB);   // actually use the memory
        total += 10;
        cout << "memhog: using " << total << " MB" << endl;
        sleep(1);
    }
    return 0;
}
