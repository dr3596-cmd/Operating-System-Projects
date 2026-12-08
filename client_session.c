#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "client_session.h"
#include "request.h"
#include "remote_executor.h"
#include "protocol.h"

static int reply_error(int sock, const char *msg) //sends a one-line error to the client in the normal protocol (chunk, then end marker)
{
    char buf[160];
    int n = snprintf(buf, sizeof buf, "Error: %s\n", msg);
    if (send_chunk(sock,buf,(size_t)n) == -1) 
        return -1;
    return send_marker(sock);
}

void *client_session(void *arg)
{
    ClientInfo *client_info = (ClientInfo *)arg; //generic pointer from pthread_create -> real type
    int sock =client_info->socket;
    char command[MAX_SIZE];

    while (1) {
        //block until a full newline-terminated command arrives. 0 = client closed, -1 = error
        int received = receive_command(sock, command, sizeof command);
        if (received==0) 
            break;
        if (received==-1) {
            log_failure(client_info, "Command reception failed", errno);
            break;
        }

        log_client_command(client_info,command);

        if (request_is_exit(command))  //exit ends only this client's session. server and other clients keep running
            break;

        //build a Task from the request (lives on the heap because the scheduler keeps pointers to it)
        char err[128];
        Task *task = calloc(1, sizeof *task);
        if (task==NULL) {
            log_failure(client_info, "Task allocation failed", ENOMEM);
            reply_error(sock, "server out of memory");
            continue; //kkeep serving this client
        }
        if (parse_request(command, client_info->id, task, err, sizeof err) == -1) {
            reply_error(sock,err); //ex: bad N: tell the client, create no task
            free(task);
            continue;
        }

        //create the process now in a stopped state. with its output pipe
        pid_t pid;
        int out_fd;
        if (task_spawn(task, &pid, &out_fd) == -1) {
            log_failure(client_info, "Task creation failed", errno);
            reply_error(sock, "server could not start the task");
            free(task);
            continue;
        }
        log_task_state(task->id, "created", task_estimate_seconds(task));

        //hand task to scheduler. it will SIGCONT the process when the task is selected
        if (scheduler_submit(task) == -1) {
            task_kill(pid); //never queued: remove the stopped process
            task_reap(pid);
            close(out_fd);
            free(task);
            reply_error(sock, "scheduler rejected the task");
            continue;
        }

        //forward output as it arrives + notices a client that disconnects while waiting in the queue
        size_t sent=0;
        int outcome=task_stream(client_info, out_fd, &sent);
        close(out_fd);

        //anything other than a clean end = must stop the task & free everything it holds
        if (outcome!=STREAM_DONE) {
            scheduler_cancel_client(client_info->id); //drop this client's queued tasks, kill the running one
            task_kill(pid); //also kills a stopped (queued) process group
            task_reap(pid); //collect exit status --no zombie
            scheduler_wait_complete(task); //wait until scheduler has released task
            free(task);
            if (outcome==STREAM_ERROR) { //local failure: report it and keep the session
                log_failure(client_info, "Output transfer failed", errno);
                reply_error(sock,"internal error");
                continue;
            }
            break; //client is gone: end session
        }

        int code = task_reap(pid); //collect worker's exit code

        //scheduler logs the NEXT task's "running" line as soon as scheduler_task_done() wakes it, so our lines must already be printed
        log_bytes_sent(client_info, sent+1); //+1 counts the blank separator line the client prints after the output
        log_task_state(task->id, "ended", task->type == TASK_PROGRAM ? 0 : -1);
        scheduler_task_done(task); //tell the scheduler this task finished
        scheduler_wait_complete(task); //wait until its done with the Task
        free(task);

        if (code==WORKER_EXIT_REQUESTED) 
            break; //parser treated the line as exit

        if (send_marker(sock) == -1) { //zero-length marker -> tells client the response is complete
            log_failure(client_info, "Marker send failed", errno);
            break;
        }
    }

    log_client_disconnected(client_info);
    close(sock); //release this client's socket
    free(client_info);//the thread owns its ClientInfo
    return NULL;
}