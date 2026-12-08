#include <sys/wait.h> //waitpid()
#include <errno.h> //errno, EINTR
#include <stdio.h> //printf(), perror(), fflush()
#include <signal.h> //SIGPIPE handling
#include <pthread.h> //pthread_create(), pthread_detach()
#include <time.h> //struct timespec
#include <string.h> //strerror()

#include "scheduler.h"
#include "log.h" //log_lock()/log_unlock()


//Scheduling constants

#define FIRST_QUANTUM_MS 3000
#define NEXT_QUANTUM_MS 7000
#define NO_QUANTUM -1

#define EXTRA_TIME 500
#define SUMMARY_MAX 256 //maximum turn records per batch 

//Log colors
#define COLOR_CREATED   "\033[34m"   // blue
#define COLOR_STARTED  "\033[32m"   // started / running; green
#define COLOR_WAITING "\033[33m"   // yellow
#define COLOR_ENDED    "\033[31m"   // red
#define COLOR_SUMMARY  "\033[30;46m"   // summary line background
#define COLOR_RESET  "\033[0m" 
#define COLOR_RUNNING "\033[36m" //cyan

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


//Global variables; all protected by scheduler_mutex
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
static int batch_has_program = 0;

// LOCK RULES:
// lock : caller ; callermust already hold the scheduler mutex
// lock : none ; the function touches no shared state (has only its arguments)

static void *scheduler_loop(void *arg);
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

    //if the removed task was the tail, update the tail
    if (queue -> tail == current){
        queue->tail = prev;
    }

    current->next == NULL;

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
            if (temp->id == last_programid)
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
    return (long long)timer.tv_sec * 1000 + timer.tv_nsec / 1000000;

}

static void deadline_after (struct timespec *deadline, long long ms)
{
    clock_gettime(CLOCK_REALTIME, deadline);
    deadline->tv_sec = deadline->tv_sec + (ms / 1000);
    deadline->tv_nsec = deadline->tv_nsec + ((ms % 1000)*1000000);

    if (deadline->tv_nsec >= 1000000000)
    {
        deadline->tv_nsec = deadline->tv_nsec - 1000000000;
        deadline->tv_sec = deadline->tv_sec + 1;
    }

}

static int remaining_sec (const Task *task)
{
    if(task->type == TASK_COMMAND)
    {
        return SHELL_NO_ESTIMATE;
    }
    // don't return negative number for time
    if (task->remaining_ms < 0)
    {
        return 0;
    }
    //round up milliseconds to seconds 
    return (int)((task->remaining_ms + 999) / 1000);

}

static int signal_task (const Task *task, int sig)
{
    if (task->pgid <= 0)
    {
        errno = ESRCH; //if the process group doesn;t exist
        return -1;
    }

    //SEND THE SIGNAL TO THE ENTIRE PROCESS GROUP 
    if(kill (-task->pgid, sig)==-1)
    {
        if(errno = ESRCH)
        {
            return 0;
        }
        return -1;
    }

    // 0 = signal sent successfully, -1=error
    return 0;

}

static void log_state(const Task *task, const char *color, const char *state)
{
    log_lock();
    printf("(%u)--- %s%s%s (%d)\n",task->id, color, state, COLOR_RESET, remaining_sec(task));
    fflush(stdout);
    log_unlock();
}

static void summary_reset(long long start_ms)
{
    summary_count = 0;
    batch_start_ms = start_ms;
    batch_active = 1;
    batch_has_program = 0;

}
static void summary_add (unsigned int task_id, long long at_ms)
{
    if (summary_count >= SUMMARY_MAX) // IF THE TABLE IS FULL, drop the record
    {
        return;
    }
    entries[summary_count].task_id = task_id;
    //store the seconds since the batch started
    entries[summary_count].at_sec = (at_ms - batch_start_ms + 500) / 1000;
    summary_count++;  

}
static void summary_print(void)
{
    //if there is nothing to print:
    if(!batch_active || summary_count == 0 || !batch_has_program){
        summary_count = 0;
        batch_active = 0;
        return;
    }

    log_lock();
    printf("%s0)",COLOR_SUMMARY);
    
    for (int i=0; i<summary_count; i++)
    {
        printf("(-P%u,(%lld))", entries[i].task_id, entries[i].at_sec);
    }

    printf("%s\n",COLOR_RESET);

    fflush(stdout);
    log_unlock();
    //reset the summary for the next batch
    summary_count = 0;
    batch_active = 0;

}

static void summary_idle(void)
{
    if(ready_queue.count == 0 && running_task == NULL)
    {
        summary_print();
    }
}

static void request_client_fork(Task *task)
{
    task->start_requested = 1;
    pthread_cond_broadcast(&done_cv);

    while (task->pgid == 0 && !task->task_done && !task->task_cancelled)
    {
        pthread_cond_wait(&scheduler_cv, &scheduler_mutex);
    }
}
// lock : self
int scheduler_start(void)
{
    pthread_t thread;
    int result = pthread_create(&thread, NULL, scheduler_loop, NULL);
    if(result != 0)
    {
        fprintf(stderr, "Failed to create scheduler thread: %s\n", strerror(result));
        return -1;
    }

    pthread_detach(thread);
    return 0;

}
int scheduler_submit(Task *task)
{
    if (task == NULL)
    {
        errno = EINVAL;
        return -1;
    }
    //lock the muutex to protect shared variable
    pthread_mutex_loc(&scheduler_mutex);
    task->state = TASK_CREATED;
    task->turns_taken = 0;
    task->task_done = 0;
    task->task_cancelled = 0;
    task->start_requested = 0;
    task->pgid = 0;
    task->next = NULL;
    task->remaining_ms = task->burst_ms;

    //if a program has no estimate or remianing time, set it to the default estimate
    if (task->type == TASK_PROGRAM && task->remaining_ms <= 0)
    {
        task->remaining_ms = DEFAULT_ESTIMATE_MS;
    }

    task->arrival_seq = next_arrival_seq++;
    if (ready_queue.count == 0 && running_task == NULL)
    {
        //start a new batch if the queue was empty and the CPU was idle
        summary_reset(now_ms());
    }

    log_state(task, COLOR_CREATED, "created");
    queue_push(&ready_queue, task);

    if(running_task != NULL)
    {
        long long running_remaining_ms = running_task->remaining_ms - (now_ms() - turn_start_ms);

        if(do_preempt(task, running_task, running_remaining_ms) == 1)
        {
            preempt_requested = 1;
        }
    }

    pthread_cond_signal(&scheduler_cv); // wake up the scheduler loop to handle preemption
    
    //unlock the mutex after updating shared state
    pthread_mutex_unlock(&scheduler_mutex);
    return 0;

}

int scheduler_wait_start(Task *task)
{
    pthread_mutex_lock(&scheduler_mutex);

    while(!task->start_requested && !task->task_cancelled)
    {
        pthread_cond_wait(&done_cv, &scheduler_mutex);
    }

    int result = task->task_cancelled ? -1 : 0;

    pthread_mutex_unlock(&scheduler_mutex);
    return result;
}
void scheduler_task_started(Task *task, pid_t pgid)
{
    pthread_mutex_lock(&scheduler_mutex);

    if(pgid > 0)
    {
        task->pgid = pgid;

        if(task->task_cancelled)
        {
            signal_task(task, SIGKILL);
        }
    }

    else {
        task->pgid = -1;
        task->task_done = 1;
    }

    pthread_cond_signal(&scheduler_cv);
    pthread_mutex_unlock(&scheduler_mutex);

}

void scheduler_task_done(Task *task)
{
    pthread_mutex_lock(&scheduler_mutex);
    task->task_done = 1;

    if(task != running_task && queue_remove(&ready_queue, task))
    {
        task->remaining_ms = 0;
        task->state = TASK_ENDED;
        log_state(task, COLOR_ENDED, "ended");
        pthread_cond_broadcast(&done_cv);
        summary_idle();
    }

    pthread_cond_broadcast(&scheduler_cv);

    pthread_mutex_unlock(&scheduler_mutex);
}

void scheduler_wait_complete(Task *task)
{
    pthread_mutex_lock(scheduler_mutex);

    while(task->state != TASK_ENDED){
        pthread_cond_wait(&done_cv, &scheduler_mutex);
    }

    pthread_mutex_unlock(&scheduler_mutex);

}
void scheduler_cancel_client(unsigned int client_id)
{
    pthread_mutex_lock(&scheduler_mutex);

    //Walk through teh ready queue
    Task *current = ready_queue.head;

    while(current != NULL)
    {
        //save the next task beofre removing the current one
        Task *next = current->next;

        if(current->client_id == client_id)
        {
            queue_remove(&ready_queue, current);

            if(current->pgid > 0)
            {
                signal_task(current, SIGKILL);
            }

            current->task_cancelled = 1;
            current->state = TASK_ENDED;
            log_state(current, COLOR_ENDED, "ended");
    
        }

        current = next;
    }

    //Check wheter the current running task belongs to this client
    if (running_task != NULL && running_task->client_id == client_id)
    {
        //Terminate the running task's process group
        running_task->task_cancelled = 1;
        signal_task(running_task, SIGKILL);
        pthread_cond_signal(&scheduler_cv);
    }

    //Wake up any clienr threads waiting for completion
    pthread_cond_broadcast(&done_cv);

    summary_idle();

    pthread_mutex_unlock(&scheduler_mutex);
    
   
}

static void *scheduler_loop(void *arg)
{
    (void)arg; //unused parameter
    pthread_mutex_lock(&scheduler_mutex);

    //keep the scheduler running infinitely
    while(1)
    {
        //wait until there is a task in the ready queue
        while(ready_queue.count == 0)
        {
            pthread_cond_wait(&scheduler_cv, &scheduler_mutex);
        }

        //select the next task and remove it from the queue 
        Task *temp = pick_next_task(&ready_queue, last_programid);
        if(temp == NULL)
        {
            //if no task is found, continue to wiat for new tasks
            continue;
        }
        //remove task form the queue
        queue_remove(&ready_queue, temp);

        //mark this task as running
        running_task = temp;
        state = TASK_RUNNING;
        turn_start_ms = now_ms();
        preempt_requested = 0;

        if(temp->type == TASK_PROGRAM)
        {
            batch_has_program = 1;
        }

        //Start the task or resume it 
        if (temp->turns_taken == 0)
        {
            log_state(temp, COLOR_STARTED, "started");
            //For the first turn, ask the client thread to frok the job.
            //The client thread must call setpgid() and save the process group ID of the child to the task ID
            //The replace the client request with the actual first start handshake

            request_client_fork(temp);

        }

        else {
            
            log_state(temp, COLOR_RUNNING, "running");
            //resume the stopeed process
            signal_task(temp, SIGCONT);
        }

        //CALCULATE THE TIME SLICE AND DEADLINE
        long long q = quantum_for(temp);
        long long slice = q;

        if(q != NO_QUANTUM && temp->remaining_ms > 0 && temp->remaining_ms < q)
        {
            slice = temp->remaining_ms + EXTRA_TIME;
        }

        struct timespec timer;
        if(q != NO_QUANTUM)
        {
            deadline_after(&timer, slice);
        }

        //Wait until the task finishes, is premempted, or times out

        while (!temp->task_done && !temp->task_cancelled && !preempt_requested)
        {
            
            if (q == NO_QUANTUM)
            {
                //COMMANDS RUN UNTIL COMPLETION OR PREEMPTION

                pthread_cond_wait(&scheduler_cv, &scheduler_mutex);
            }

            else{
                int result = pthread_cond_timedwait(&scheduler_cv, &scheduler_mutex, &timer);
            

                if(result == ETIMEDOUT)
                {
                    break;
                }

            }
        }

        // Calculate elapsed time and update task information
        long long elapsed_ms = now_ms() - turn_start_ms;

        if(elapsed_ms < 0)
        {
            elapsed_ms = 0;
        }

        if (temp->type == TASK_PROGRAM)
        {
            temp->remaining_ms = temp->remaining_ms - elapsed_ms;

            if(temp->remaining_ms < 0 || temp->task_done)
            {
                temp->remaining_ms = 0;
            }
        }

        temp->turns_taken++;

        summary_add(temp->id, now_ms());

        if(temp->type == TASK_PROGRAM)
        {
            last_programid = temp->id;
        }

        running_task = NULL;

        if (temp->task_done || temp->task_cancelled)
        {
            temp->state = TASK_ENDED;

            log_state(temp, COLOR_ENDED, "ended");

            pthread_cond_broadcast(&done_cv);
        }

        else {
            //stop the process until its next turn
            signal_task(temp, SIGSTOP);
            temp->state = TASK_WAITING;
            log_state(temp, COLOR_WAITING, "waiting");

            queue_push(&ready_queue, temp);
        }

        summary_idle();
    }

    pthread_mutex_unlock(&scheduler_mutex);

    return NULL;


}
