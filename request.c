#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "request.h"

#define DEMO_MAX_N 3600 //upper bound on N (1 hr of simulated work)

int request_is_exit(const char *line)
{
    char word[MAX_SIZE];
    return sscanf(line,"%255s",word)==1 && strcmp(word,"exit")==0; //read only the 1st whitespace-separated word, at most MAX_SIZE-1 chars
}

int parse_request(const char *line, unsigned int client_id, Task *task, char *err, size_t errlen)
{
    if (strlen(line) >= sizeof task->command) { //Task's cmd buffer is MAX_SIZE. longer line cant be stored
        snprintf(err, errlen, "command too long");
        return -1;
    }

    snprintf(task->command, sizeof task->command, "%s", line); //defdault assume a plain shell cmd. check to upgrade it to a program
    task->id = client_id; //label tasks by client number
    task->client_id = client_id; //used by scheduler_cancel_client()
    task->type = TASK_COMMAND;
    task->burst_ms = SHELL_NO_ESTIMATE;
    task->state = TASK_CREATED;

    //split a copy: strtok_r writes '\0' into the string it scans, keep original intact
    char copy[MAX_SIZE];
    char *save = NULL;
    snprintf(copy, sizeof copy, "%s", line);
    char *first = strtok_r(copy," \t", &save);

    if (first==NULL || strpbrk(line, "|<>;&\"'") != NULL || strchr(first,'/') == NULL) {
        return 0; //shell cmds that need the parser (pipes, redirections, ';', '&', quotes, 1st word without '/' .. 
    }

    //a single path-style command (./demo 5, /usr/bin/foo) is a schedulable program --unknown programs have no known runtime, so they get default estimate
    task->type = TASK_PROGRAM;
    task->burst_ms = DEFAULT_ESTIMATE_MS;

    if (strcmp(strrchr(first,'/')+1, "demo") != 0) { //oonly demo carries an estimate in its arg --any other prog is done
        return 0;
    }

    char *arg = strtok_r(NULL, " \t", &save); //demo needs exactl 1 arg: N
    if (arg==NULL) {
        snprintf(err, errlen, "demo needs N, for example ./demo 5");
        return -1;
    }
    if (strtok_r(NULL, " \t", &save) != NULL) {
        snprintf(err, errlen, "demo takes exactly one argument");
        return -1;
    }

    //strtol with an end pointer catches "abc", "5abc" and "" (no digits consumed or trailing junk)
    char *end;
    errno=0;
    long n = strtol(arg, &end, 10);
    if (end==arg || *end != '\0') {
        snprintf(err, errlen, "N must be a whole number");
        return -1;
    }
    if (errno==ERANGE || n>DEMO_MAX_N) {
        snprintf(err, errlen, "N is too large (max %d)", DEMO_MAX_N);
        return -1;
    }
    if (n<1) {
        snprintf(err, errlen, "N must be at least 1");
        return -1;
    }

    task->burst_ms = n * 1000LL; //each unit of N is one simulated sec
    return 0;
}