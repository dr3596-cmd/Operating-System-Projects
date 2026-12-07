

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

static void *scheduler_loop(void *arg); //forward declaration: used by scheduler_start()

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
    if (summary_count >= SUMMARY_MAX) return; //HINT: first line -- table full, drop the record

    // store task_id in entries[summary_count].task_id
    // convert the time to seconds since the batch started: (at_ms - batch_start_ms) / 1000
    //   and store it in entries[summary_count].at_sec
    // increment summary_count
}

static void summary_print(void)
{
    if (!batch_active || summary_count == 0) return; //HINT: first line -- nothing to print

    // print a header line, e.g. "Execution summary:" (match the assignment's format)
    // loop i = 0 .. summary_count-1 and print one line per turn: task id + entries[i].at_sec
    //   (the spec usually wants something like: P1(3) -> P2(5) -> P1(12) ...)
    // fflush(stdout) so the summary isn't interleaved with log output
    // reset: summary_count = 0; batch_active = 0;
}

// lock : self
int scheduler_start(void)
{
    pthread_t thread; //HINT: first line -- handle for the scheduler thread

    // create the scheduler thread: pthread_create(&thread, NULL, scheduler_loop, NULL)
    //   on failure: perror / log and return -1
    // pthread_detach(thread) -- nobody joins it, it runs for the server's lifetime
    // return 0 on success
    // (server.c's main() should call this once before the accept loop)
}

// lock : self
int scheduler_submit(Task *task)
{
    pthread_mutex_lock(&scheduler_mutex); //HINT: first line -- all queue/state edits under the lock

    // fill scheduler-owned fields:
    //   task->state = TASK_WAITING; task->turns_taken = 0; task->task_done = 0; task->task_cancelled = 0;
    //   task->remaining_ms = task->burst_ms (commands: SHELL_NO_ESTIMATE / programs: burst or DEFAULT_ESTIMATE_MS)
    //   task->arrival_seq = next_arrival_seq++;
    // if the queue is empty AND nothing is running -> a new batch begins: summary_reset(now_ms())
    // queue_push(&ready_queue, task)
    // preemption check: compute how much time the running task really has left
    //   (running_task->remaining_ms - (now_ms() - turn_start_ms))
    //   if do_preempt(task, running_task, that_value) -> preempt_requested = 1
    // wake the scheduler thread: pthread_cond_signal(&scheduler_cv)
    // unlock the mutex, return 0
}

// lock : self
void scheduler_wait_complete(Task *task)
{
    pthread_mutex_lock(&scheduler_mutex); //HINT: first line

    // while (!task->task_done && !task->task_cancelled)
    //     pthread_cond_wait(&done_cv, &scheduler_mutex);   -- loop guards against spurious wakeups
    // unlock the mutex
    // after this returns the client thread owns the Task again (it may free it)
}

// lock : self
void scheduler_cancel_client(unsigned int client_id)
{
    pthread_mutex_lock(&scheduler_mutex); //HINT: first line

    // walk ready_queue; for each task with task->client_id == client_id:
    //   save next pointer first, queue_remove(&ready_queue, t), mark t->task_cancelled = 1, t->state = TASK_ENDED
    // if running_task belongs to this client:
    //   signal_task(running_task, SIGKILL) (if it was stopped it still dies; SIGCONT not needed for SIGKILL)
    //   running_task->task_cancelled = 1; preempt_requested = 1 so the loop stops waiting on it
    // pthread_cond_broadcast(&done_cv)      -- release anyone in scheduler_wait_complete
    // pthread_cond_signal(&scheduler_cv)    -- let the scheduler pick something else
    // unlock the mutex
}

// lock : self (owns the mutex except while sleeping in cond waits)
static void *scheduler_loop(void *arg)
{
    (void)arg; //HINT: first line -- unused parameter

    // pthread_mutex_lock(&scheduler_mutex)
    // for (;;) {
    //   1. while (ready_queue.count == 0) pthread_cond_wait(&scheduler_cv, &scheduler_mutex);
    //   2. Task *t = pick_next_task(&ready_queue, last_programid); queue_remove(&ready_queue, t);
    //   3. running_task = t; t->state = TASK_RUNNING; turn_start_ms = now_ms(); preempt_requested = 0;
    //   4. start / resume it:
    //        first turn  -> let it launch (client thread forks; it must setpgid() and store t->pgid)
    //        later turns -> signal_task(t, SIGCONT)
    //   5. long long q = quantum_for(t);  slice = (q == NO_QUANTUM) ? run to completion : min(q, t->remaining_ms)
    //      build a deadline with deadline_after(&ts, slice)
    //   6. wait: while (!t->task_done && !preempt_requested)
    //              if (pthread_cond_timedwait(&scheduler_cv, &scheduler_mutex, &ts) == ETIMEDOUT) break;
    //        (commands: plain pthread_cond_wait, no deadline)
    //   7. elapsed = now_ms() - turn_start_ms; t->remaining_ms -= elapsed; t->turns_taken++;
    //      summary_add(t->id, now_ms());
    //   8. if t->task_done or t->task_cancelled -> t->state = TASK_ENDED; pthread_cond_broadcast(&done_cv);
    //      else (quantum expired or preempted) -> signal_task(t, SIGSTOP); t->state = TASK_WAITING;
    //           queue_push(&ready_queue, t);
    //   9. if t->type == TASK_PROGRAM: last_programid = t->id  (used by pick_next_task to avoid back-to-back)
    //  10. running_task = NULL;
    //      if (ready_queue.count == 0) summary_print();   -- batch finished
    // }
    // return NULL;  (never reached)
}
