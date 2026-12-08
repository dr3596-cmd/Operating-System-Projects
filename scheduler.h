#ifndef SCHEDULER_H
#define SCHEDULER_H

#include <stddef.h> //size_t
#include <sys/types.h> //pid_t



#include "parser.h" //MAX_SIZE for command lines

// LOCK RULES:
// lock : caller ; callermust already hold the scheduler mutex
// lock : self ;the function locks and unlocks the scheduler mutex itself
// lock : none ; the function touches no shared state (has only its arguments)

//Scheduling constants

#define DEFAULT_ESTIMATE_MS 5000
#define SHELL_NO_ESTIMATE -1


// Types

typedef enum {
    TASK_COMMAND,
    TASK_PROGRAM
} TaskType;

typedef enum {
    TASK_CREATED,
    TASK_WAITING,
    TASK_RUNNING,
    TASK_ENDED
} TaskState;

typedef struct Task
{
    unsigned int id;
    unsigned int client_id;
    TaskType type;
    TaskState state;
    char command[MAX_SIZE];
    long long burst_ms;
    long long remaining_ms;
    int turns_taken;
    pid_t pgid;
    unsigned long arrival_seq;
    int task_done;
    int task_cancelled;

    int start_requested;

    struct Task *next; //next task in queue
}Task;


// lock : self
int scheduler_start(void);

int scheduler_submit(Task *task);

int scheduler_wait_start(Task *task);

void scheduler_task_started(Task *task, pid_t pgid);

void scheduler_task_done(Task *task);

void scheduler_wait_complete(Task *task);

void scheduler_cancel_client(unsigned int client_id);

#endif

