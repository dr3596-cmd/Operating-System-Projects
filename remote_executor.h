#ifndef REMOTE_EXECUTOR_H
#define REMOTE_EXECUTOR_H

#include <stddef.h> //size_t.

#include "log.h" //ClientInfo (number, ip, port,...) and shared log functions
#include "scheduler.h" //Task

#define WORKER_EXIT_REQUESTED 10 //worker exit code meaning parser saw an exit cmd

enum { STREAM_DONE = 0, STREAM_CLIENT_GONE = 1, STREAM_ERROR = -1 }; //results of task_stream()

//creates task's process. with its output piped back and the process left STOPPED in its own process group (task->pgid is set)
//scheduler resumes it with SIGCONT. 
//rets 0 and sets *pid_out and *out_fd (read end of the output pipe), or -1 with errno
int task_spawn(Task *task, pid_t *pid_out, int *out_fd);

//forwards tasks output to client as it arrives, counting bytes in *bytes_sent
//ret STREAM_DONE @ end of output, STREAM_CLIENT_GONE if client disconnected, STREAM_ERROR on local failure
int task_stream(const ClientInfo *client, int out_fd, size_t *bytes_sent);

//waits for the process and returns its exit code, or -1
int task_reap(pid_t pid);

//kills the whole process group (works on stopped processes) (called before task_reap)
void task_kill(pid_t pid);

//estimate shown in the log: seconds for programs, SHELL_NO_ESTIMATE for shell cmds
int task_estimate_seconds(const Task *task);


//parse & execute 1 complete cmd
//returns: 0 if request handled, 1 if exit cmd, -1 if execution-wrapper or output handling failure
int execute_remote_command(const char *command, const ClientInfo *client);



#endif