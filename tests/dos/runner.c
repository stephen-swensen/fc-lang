/* Runs each program named in list.txt, in DOS: its output goes to <name>.err
 * and its exit status to results.txt, which is closed after every line: DOSBox
 * writes a file through to the host only then, and the host watches it to find
 * a hang. */
#include <fcntl.h>
#include <process.h>
#include <stdio.h>
#include <unistd.h>

static void note(const char *id, const char *what) {
    FILE *res = fopen("results.txt", "a");
    if (!res) return;
    fprintf(res, "%s %s\n", id, what);
    fclose(res);
}

int main(void) {
    FILE *list = fopen("list.txt", "r");
    if (!list) return 1;
    int saved_out = dup(1), saved_err = dup(2);
    char id[9];
    while (fscanf(list, "%8s", id) == 1) {
        char exe[16], err[16];
        sprintf(exe, "%s.exe", id);
        sprintf(err, "%s.err", id);
        note(id, "start");
        int fd = open(err, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        dup2(fd, 1);
        dup2(fd, 2);
        close(fd);
        int rc = spawnl(P_WAIT, exe, exe, (char *)0);
        dup2(saved_out, 1);
        dup2(saved_err, 2);
        char status[12];
        sprintf(status, "%d", rc);
        note(id, status);
    }
    return 0;
}
