#include <iostream>
#include <cstdio>
#include <cstring>

using namespace std;

int main() {
    const char *path = "/tmp/sandbox_filetest.dat";
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        perror("filewriter: cannot open file");
        return 1;
    }

    char block[1024 * 1024];   // 1 MB
    memset(block, 'A', sizeof(block));

    for (int mb = 1; mb <= 50; mb++) {   // safety cap: 50 MB
        if (fwrite(block, 1, sizeof(block), f) != sizeof(block)) {
            perror("filewriter: write failed");
            fclose(f);
            remove(path);
            return 1;
        }
        fflush(f);
        cout << "filewriter: wrote " << mb << " MB" << endl;
    }

    fclose(f);
    remove(path);
    return 0;
}
