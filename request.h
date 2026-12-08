#ifndef REQUEST_H
#define REQUEST_H

#include <stddef.h>
#include "scheduler.h" //Task, TaskType, DEFAULT_ESTIMATE_MS, SHELL_NO_ESTIMATE

//ret 1 if line is an exit request (first word is "exit"), the same rule the client uses
int request_is_exit(const char *line);

//fills in *task from one client request line. shell cmds become TASK_COMMAND with no estimate. 
//Programs (first word contains '/') become TASK_PROGRAM. "./demo N" gets an estimate of N seconds. any other program gets default estimate.
//ret 0 on success or -1 with reason if request is invalid (bad N)
int parse_request(const char *line, unsigned int client_id, Task *task, char *err, size_t errlen);

#endif