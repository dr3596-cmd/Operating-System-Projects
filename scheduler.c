#include <sys/wait.h> //waitpid()
#include <errno.h> //errno, EINTR
#include <stdio.h> //printf(), perror(), fflush()
#include <signal.h> //SIGPIPE handling
#include <pthread.h> //pthread_create(), pthread_detach()
#include <time.h> //struct timespec
#include <string.h> //strerror()

#include "scheduler.h"
#include "log.h" //log_lock()/log_unlock()

/* This program is the implementation of the scheduler; One scehduler simulates a single CPU and combines Round Robin
(3 s first turn, 7 s later turns) with shortest remaining job first (SRJF)

Shell commands have priority,run in arrival order and are never preempted. A program is never
given two turns in a row while another program is ready. A newly arrived program preempts
the running program only if its estimate is strictly smaller tahn the running task's remaining time
*/

//Scheduling constants

#define FIRST_QUANTUM_MS 3000 // first turn of a program so short jobs finish first
#define NEXT_QUANTUM_MS 7000 //subsequent turns after a first turn stops early by preemption
#define NO_QUANTUM -1 //shell commands; no time limit because they run to completion

#define EXTRA_TIME 500 // extra time on a task's expected last turn
#define SUMMARY_MAX 256 //maximum turn records per batch; extra records are dropped

//Log colors for demo outputs (in testing)
#define COLOR_CREATED   "\033[34m"   // blue
#define COLOR_STARTED  "\033[32m"   // started / running; green
#define COLOR_WAITING "\033[33m"   // yellow
#define COLOR_ENDED    "\033[31m"   // red
#define COLOR_SUMMARY  "\033[30;46m"   // summary line background
#define COLOR_RESET  "\033[0m" 
#define COLOR_RUNNING "\033[36m" //cyan

//the strcuture of the waiting queue, kept in arrival order; the scheduler can choose from anywhere 
typedef struct {
    Task *head; //oldest task which is NULL when empty
    Task *tail; //newest task
    size_t count; //number of queue tasks
} TaskQueue;

//EXECUTION SUMMAY PROVIDE ONE RECORD PER FINISHED TURN
typedef struct {
    unsigned int task_id; //task that give up the CPU
    long long at_sec; //seconds since the batch started when it got interrupted
}SummaryEntry;


//Global variables; all protected by scheduler_mutex
static pthread_mutex_t scheduler_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t scheduler_cv = PTHREAD_COND_INITIALIZER; //the scheduler thread waits here; new task
//preemption, task ended,...
static pthread_cond_t done_cv = PTHREAD_COND_INITIALIZER; //client threads wait here; first turn granted, task ended

//Task bookkeeping

static TaskQueue ready_queue = {NULL, NULL, 0};

static Task *running_task = NULL; //task holding the CPU, NULL when idle

static long long turn_start_ms = 0; //now_ms() when the running task's turn began

static int preempt_requested = 0; //set by the scheduler_submit() function when the running program must give up the CPU right away

static unsigned int last_programid = 0; 

static unsigned long next_arrival_seq = 0;

static SummaryEntry entries[SUMMARY_MAX];
static int summary_count = 0;
static long long batch_start_ms = 0;
static int batch_active = 0; //1 while a batch of tasks is being executed
static int batch_has_program = 0;

// LOCK RULES:
// lock : caller ; callermust already hold the scheduler mutex
// lock : none ; the function touches no shared state (has only its arguments)

static void *scheduler_loop(void *arg); //scheduler loop function prototype


// Scheduler Queue Management Functions

// lock : caller
//Add a new task at the tail of the queue in the scheduler, so arrival order is preserved
static void queue_push(TaskQueue *queue, Task *task)
{
    task->next = NULL;
    if (queue->tail == NULL){ //for empty queue; the task is both head and tail
        queue->head = task;
        queue->tail = task;
    }
    else {
        queue->tail->next = task;
        queue->tail = task;
    }

    queue->count++;
   
}

//Unlink one specific task from anywhere in the queue (head, middle or tail)
// The function returns 1 if the task was found and removed, 0 if it was not in the queue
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

    current->next = NULL; // a removed task keeps no link in the queue

    //update the queue count
    queue->count--;
    return 1; //task was found and removed

}

// Scheduler Task selection

// Choose the next task to run withput removing it from the queue;
//The oldest shell command i.e smallest arrival_seq always come first
//Otherwise the program with the shortest remaining time is chosen, skipping the progra, that has the
//last program turn; we follow arrival order for this

//Else, the last-run program mainly if it is the only program ready is run.

//NULL is returned only if the queue is empty 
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

    //priority 2; Best program ; SRJF, avoiding back-to-back execution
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

    return 0;//equal or larger estimates waits

}

//Length of the task's next turn in milliseconds
static long long quantum_for(const Task *task)
{
    if (task->type == TASK_COMMAND)
    {
        return NO_QUANTUM;
    }

    //first execution gets shorter quantum 
    if(task->turns_taken == 0)
    {
        return FIRST_QUANTUM_MS;
    }

    //following executons get the longer quantum; a first cut short by preemption still counts as a turn, so 
    //the longer quantum after an interrupted first turn rule is followed 
    else {
        return NEXT_QUANTUM_MS;
    }

}

//TIMIMG FUNCTIONS 

//current time in milliseconds from CLOCK_MONOTONIC; used to measure how ling a turn lasted
static long long now_ms(void)
{
    struct timespec timer; 
    clock_gettime(CLOCK_MONOTONIC, &timer);
    return (long long)timer.tv_sec * 1000 + timer.tv_nsec / 1000000;

}

//Absolute time "now+ms" for pthread_cond_timewait(); the condition varibale uses its default
// sung CLOCK_REALTIME ensures the deadline is built from the same clock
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

//Remaining time in seconds for the log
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

//Send sig to the task's whole process group (-pgid), so the worker and the real program receive it
//this function returns 0 if sent, or if the group already exited (ESRCH: normal race, -1 otherwise)
static int signal_task (const Task *task, int sig)
{
    if (task->pgid <= 0)
    {
        errno = ESRCH; //if the process group doesn't exist (not forked yet, or fork failed)
        return -1;
    }

    //SEND THE SIGNAL TO THE ENTIRE PROCESS GROUP 
    if(kill (-task->pgid, sig)==-1)
    {
        if(errno == ESRCH) //if the process exited just before the signal there is nothing to pause/kill
        {
            return 0;
        }
        return -1;
    }

    // 0 = signal sent successfully, -1=error
    return 0;

}

//Print one state line in the sample format : "(5)--- running(9)" when states are changed
//the changes hsiuld be logged
static void log_state(const Task *task, const char *color, const char *state)
{
    log_lock();
    printf("(%u)--- %s%s%s (%d)\n",task->id, color, state, COLOR_RESET, remaining_sec(task));
    fflush(stdout);
    log_unlock();
}

//Start a summary btach; start_ms becomes elasped time 0
static void summary_reset(long long start_ms)
{
    summary_count = 0;
    batch_start_ms = start_ms;
    batch_active = 1;
    batch_has_program = 0;

}

//record that task_id gave up the CPU time at_ms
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

//Print the summary lines once all submitted tasks are done and reset it after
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
        printf("-P%u-(%lld))", entries[i].task_id, entries[i].at_sec);
    }

    printf("%s\n",COLOR_RESET);

    fflush(stdout);
    log_unlock();
    //reset the summary for the next batch
    summary_count = 0;
    batch_active = 0;

}

//Print the summary if the scheudler just becomae idle i.e., nothing is queued 
static void summary_idle(void)
{
    if(ready_queue.count == 0 && running_task == NULL)
    {
        summary_print();
    }
}

// lock : self
//Create the scheduler threads which call the scheduler loop to complete scheduling tasks
//Once all threads are done, they are detached from the scheduler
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

//thsi function carries out the handling of tasks done by the scheduler; it defines what should be done
//when the programs are being started and run, by managing which program goes first, teh rules for preemption 
//and hwo the remaining time isbutilized to order program execution around
int scheduler_submit(Task *task)
{
    if (task == NULL)
    {
        errno = EINVAL;
        return -1;
    }
    //lock the mutex to protect shared variable
    pthread_mutex_lock(&scheduler_mutex);
    task->state = TASK_CREATED;
    task->turns_taken = 0;
    task->task_done = 0;
    task->task_cancelled = 0;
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
//This function called by the client thread after waitpid(); the task's process has exited.
//Locks, sets task_done to to 1, broadcats,a nd unlocks. The boradcast goes to scheduler_cv, the condition
//varibale the scheduker thread waits on, so it ends the running turn immediately. 
//broadcasting only done_cv would wake client threads onlu, not the scheduler which would keep the CPU "busy" until the quantum expired, or forever a command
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
// This functions defines what the scheudler waits fir before all its runs can be marked complete
void scheduler_wait_complete(Task *task)
{
    pthread_mutex_lock(&scheduler_mutex);

    //we do wait until TASK_ENDED so that all pointers are freed by the time the scheduler finishes its bookkeeping
    while(task->state != TASK_ENDED){
        pthread_cond_wait(&done_cv, &scheduler_mutex);
    }

    pthread_mutex_unlock(&scheduler_mutex);

}

//This function is aclled by a client thread when its client disconnects. Removes every task this client still has
//in the ready queue, kills each one's process group with SIGKILL (this works even on stopped processes), and marks it as cancelled and ended.
//If thsi client's task is the one running right now, it kills that process and wakes the scheduler's loop
//which then ends the turn and records the task as ended. 

//finally it wakes every thread blocked in scheduler_wait_complete() so they can release
//their tasks, and prints the execution summary if no work is left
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

//This defiens the scheduler thread operations; the schduler thread runs for the server's whole lifetime. Each pass through the loop is one execution turn 
//which includes wiating fir a reasy task, choosing one with pick_next_task(), then resume its process group with SIGCONT
//Shell commands run until they finish; programs run until they finish, use up their quantum (quantum_for()),
//or are preempted by scheduler_submit(). After the turn, ot updates the task's remaining time and records the turn in 
//the execution summary. A finished or cancelled task is marked ended and its client thread is woken. 

//An unfinished task is paused with SIGSTOP and put back in the queue. When the queue and the CPU are both idle, ir pirnts the
//execution summary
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
        temp->state = TASK_RUNNING;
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
            //resume the process client thread already created and stopped
            signal_task(temp, SIGCONT);

        }

        else {
            
            log_state(temp, COLOR_RUNNING, "running");
            //resume the stopeed process
            signal_task(temp, SIGCONT);
        }

        //CALCULATE THE TIME SLICE AND DEADLINE
        long long q = quantum_for(temp);
        long long slice = q;

        if(q != NO_QUANTUM && temp->remaining_ms > 0 && temp->remaining_ms <= q)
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

        summary_add(temp->client_id, now_ms());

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
