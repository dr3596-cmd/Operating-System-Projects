#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char *argv[])
{
    if (argc!=2) { //exactly 1 arg required
        fprintf(stderr, "Usage: %s N\n", argv[0]);
        return 1;
    }

    char *end;
    errno = 0;
    long n = strtol(argv[1], &end, 10);
    if (errno!=0 || end==argv[1] || *end!='\0' || n<1) { //convert N safely: reject empty input, trailing junk, overflow, and vals <1
        fprintf(stderr, "Error: N must be a positive integer\n");
        return 1;
    }

    for (long i=1; i<=n; i++) {
        printf("Demo %ld/%ld\n", i, n);
        fflush(stdout); //send this line now, not @ exit

        for (int k=0; k<10; k++) { //1 simulated sec. slept as ten 0.1steps. sleep timers keep running while process is stopped, so single sleep(1) could finish right after SIGCONT & lose work --short steps bound that loss to ~0.1s
            usleep(100000);
        }
    }
    return 0;
}