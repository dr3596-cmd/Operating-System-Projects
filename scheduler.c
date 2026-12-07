

#include <sys/wait.h> //waitpid()
#include <errno.h> //errno, EINTR
#include <stdio.h> //printf(), perror(), fflush()
#include <signal.h> //SIGPIPE handling
#include <pthread.h> //pthread_create(), pthread_detach()
#include <time.h> //struct timespec


#include "scheduler.h"


//Scheduling constants

#define FIRST_QUANTUM_MS 3000
#define NEXT_QUANTUM_MS 7000
#define NO_QUANTUM -1
#define SUMMARY_MAX 256 //maximum turn records per batch 

typedef struct {
    Task *head;
    Task *tail;
    size_t count;
} TaskQueue;

//EXECUTION SUMMAY PROVIDE ONE RECORD PER FINISHED TURN
typedef struct {
    unsigned int task_id;
    long long at_sec;
}SummaryEntry;


//Global variables
static pthread_mutex_t scheduler_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t scheduler_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t done_cv = PTHREAD_COND_INITIALIZER;

//task bookkeeping

static TaskQueue ready_queue = {NULL, NULL, 0};

static Task *running_task = NULL;

static long long turn_start_ms = 0;

static int preempt_requested = 0;

static unsigned int last_programid = 0;

static unsigned long next_arrival_seq = 0;

static SummaryEntry entries[SUMMARY_MAX];
static int summary_count = 0;
static long long batch_start_ms = 0;
static int batch_active = 0;

// LOCK RULES:
// lock : caller ; callermust already hold the scheduler mutex
// lock : none ; the function touches no shared state (has only its arguments)

// Scheduler Queue Management Functions

// lock : caller
//Add a new task to the queue in the scheduler
static void queue_push(TaskQueue *queue, Task *task)
{
    task->next = NULL;
    if (queue->tail == NULL){
        queue->head = task;
        queue->tail = task;
    }
    else {
        queue->tail->next = task;
        queue->tail = task;
    }

    queue->count++;
   
}

//remove a task once it is its turn to be completed
static int queue_remove(TaskQueue *queue, Task *task)
{
    Task *prev = NULL;
    Task *current = queue->head;

    //Go through the queue until we find the task
    while (current != NULL && current != task)
    {
        prev = current;
        current = current -> next;
    }

    //if task is not found
    if (current == NULL)
    {
        return 0;
    }
    //unlink the task from the queue 
    if (prev == NULL)
    {
        queue -> head = current -> next;
    }

    else {
        prev -> next = current -> next;
    }

    current->next == NULL;

    //if the removed task was the tail, update the tail
    if (queue -> tail == current){
        queue->tail = prev;
    }

    //update the queue count
    queue->count--;
    return 1; //task was found and removed

}

// Scheduler Task selection
static Task *pick_next_task(const TaskQueue *queue, unsigned int last_programid)
{
    Task *old_cmd = NULL;
    // Go through the queue and find the first task with less remianing time that isn't the last run program
    Task *best = NULL;
    Task *fallback = NULL;
    Task *temp = queue->head;

    // A pass over the queue to track these three tasks

    while (temp != NULL)
    {
        if (temp->type == TASK_COMMAND)
        {
            if (old_cmd == NULL || temp->arrival_seq < old_cmd->arrival_seq)
            {
                old_cmd = temp;
            }
        }

        //Track the last run program as fallback
        else if (temp->type == TASK_PROGRAM)
        {
            if (temp->programid == last_programid)
            {
                fallback = temp;
            }

            else {
                if (best == NULL || temp->remaining_ms < best->remaining_ms || (temp->remaining_ms == best->remaining_ms && temp->arrival_seq < best->arrival_seq))
                {
                    best = temp;
                }
            }
        }

        temp = temp->next;

    }

    //Priotity 1; shell commands 
    if (old_cmd != NULL)
    {
        return old_cmd;
    }

    //priority 2; Best prgram ; SRJF, avoiding back-to-back execution
    if (best != NULL)
    {
        return best;
    }

    //priority 3; last-run program; if it is the only program remaining

    return fallback; 
}

//lock : none
static int do_preempt(const Task *new_task, const Task *running, long long running_remaining_ms)
{
    //1; means preempt , 0;no preemption
    //when the CPU is idle, a new task is picked 
    if (running == NULL)
    {
        return 0;
    }

    //if running task is a command, ir shouldn't be interrupted
    if (running->type == TASK_COMMAND)
    {
        return 0;
    }

    //if new task is a command, running task is a program
    if(new_task->type == TASK_COMMAND && running->type == TASK_PROGRAM)
    {
        return 1;
    }

    //if both are programs, preempet only if teh new task ahs less time remaining
    if (new_task->type == TASK_PROGRAM && running->type == TASK_PROGRAM){
        if (new_task->remaining_ms < running_remaining_ms)
        {
            return 1;
        }
    }

    return 0;

}

static long long quantum_for(const Task *task)
{
    if (task->type == TASK_COMMAND)
    {
        return NO_QUANTUM;
    }

    //first execution gets longer quantum 
    if(task->turns_taken == 0)
    {
        return FIRST_QUANTUM_MS;
    }

    //following executons get the shorter quantum 
    else {
        return NEXT_QUANTUM_MS;
    }

}

//TIMIMG FUNCTIONS 
static long long now_ms(void)
{
    struct timespec timer; 
    clock_gettime(CLOCK_MONOTONIC, &timer);
    return tv_sec * 1000 + tv_nsec / 1000000;

}

static void deadline_after (struct timespec *deadline, long long ms)
{
    clock_gettime(CLOCK_REALTIME, deadline);
    tv_sec = tv_sec + (ms / 1000);
    tv_nsec = tv_nsec + ((ms % 1000)*1000000);

    if (tv_nsec >= 1000000000)
    {
        tv_nsec = tv_nsec - 1000000000;
        tv_sec = tv_sec + 1;
    }

}

static int remaining_sec (const Task *task)
{
    if(task->type == TASK_COMMAND)
    {
        return SHELL_NO_STIMATE;
    }
    // don't return negative number for time
    if (task->remaining_ms < 0)
    {
        return 0;
    }
    //round up milliseconds to seconds 
    return (int)(task->remaining_ms + 999) / 1000;

}

static int signal_task (const Task *task, int sig)
{
    if (task->pgid <= 0)
    {
        errno = ESRCH; //if the process group doesn;t exist
        return -1;
    }

    //SEND THE SIGNAL TO THE ENTIRE PROCESS GROUP 
    int result = kill (-task->pgid, sig);

    // 0 = signal sent successfully, -1=error
    return result;


}

static void summary_reset(long long start_ms)
{
    summary_count = 0;
    batch_start_ms = start_ms;
    batch_active = 1;

}

static void summary_add (unsigned int task_id, long long at_ms);
{
    

}

static void summary_print(void)
{

}

// lock : self
int scheduler_start(void)
{

}

int scheduler_submit(Task *task)
{

}

void scheduler_wait_complete(Task *task)
{

}

void scheduler_cancel_client(unsigned int client_id)
{

}

static void *scheduler_loop(void *arg)
{

}
