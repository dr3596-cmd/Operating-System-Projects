#include <errno.h> //errno , error consts
#include <fcntl.h> //open(), O_RDONLY.
#include <stdio.h> //fwrite(), fflush(), fprintf(), perror()
#include <stdlib.h> //calloc(), free()
#include <string.h> //strlen(), memcpy()
#include <sys/types.h> //pid_t, ssize_t
#include <sys/wait.h> //waitpid(), child-status macros
#include <sys/socket.h>
#include <unistd.h> //pipe(), fork(), dup2(), read(), close(), _exit()
#include <signal.h> //signal(), SIGPIPE, SIG_DFL
#include <poll.h>

#include "parser.h"
#include "executor.h"
#include "remote_executor.h"
#include "protocol.h"

//worker's outcomes
#define WORKER_COMPLETE 0
#define WORKER_FAILED 20

static void finish_worker(int exit_code) //finish worker w/o running inherited parent exit handlers
{
    if (fflush(stdout)==EOF) {
        exit_code = WORKER_FAILED;
    }

    if (fflush(stderr)==EOF) {
        exit_code = WORKER_FAILED;
    }

    _exit(exit_code); //doesnt flush stdio, so we flush before
}

static void prepare_worker_io(int capture_read, int capture_write) //child-side setup shared by commands and programs --send stdout & stderr into captured pipe, give stdin /dev/null, and close every other inherited descriptor
{
    close(capture_read); //worker writes captured output, doesnt read the pipe

    if (dup2(capture_write, STDOUT_FILENO)==-1) { //connect normal command output to the capture pipe
        perror("Worker: stdout redirection failed");
        _exit(WORKER_FAILED);
    }

    if (dup2(capture_write, STDERR_FILENO)==-1) { //connect error output to the same capture pipe
        perror("Worker: stderr redirection failed");
        _exit(WORKER_FAILED);
    }

    close(capture_write); //stdout & stderr now refer to the pipe, so original closed

    if (signal(SIGPIPE,SIG_DFL)==SIG_ERR) { //supervising server ignores SIGPIPE for socket writes
        perror("Worker: SIGPIPE reset failed");
        finish_worker(WORKER_FAILED);
    }

    int input_fd = open("/dev/null", O_RDONLY); //cannot let commands read from the server operator's terminal. /dev/null =>immediate EOF

    if (input_fd==-1) {
        perror("Worker: opening /dev/null failed");
        finish_worker(WORKER_FAILED);
    }

    if (dup2(input_fd, STDIN_FILENO)==-1) {
        perror("Worker: stdin redirection failed");
        close(input_fd);
        finish_worker(WORKER_FAILED);
    }

    //stdin now has its own reference to /dev/null
    close(input_fd);

    long max_fd = sysconf(_SC_OPEN_MAX);

    if (max_fd < 0 || max_fd>4096){
        max_fd = 4096;
    }

    for (int fd = STDERR_FILENO + 1; fd < max_fd; fd++){
        close(fd);
    }

}


static void run_command_worker(const char *command) //run parsing & execution in worker. called after fork() in child
{
    char line[MAX_SIZE];
    memcpy(line, command, strlen(command) + 1); //work on copy cuz find_pipes() modifies the line when splitting pipelines

    Command *commands = calloc(MAX_SIZE, sizeof(*commands)); //alloc Command array on heap

    if (commands==NULL) {
        perror("Worker: command allocation failed");
        finish_worker(WORKER_FAILED);
    }

    int parse_result = -1; //same parser entry point as local shell
    int command_count = find_pipes(line, commands, &parse_result);

    if (parse_result==1) {
        free(commands); //report exit to parent instead of terminating parent
        finish_worker(WORKER_EXIT_REQUESTED);
    }

    if (parse_result==2) {
        execute_commands(commands, command_count); //Phase 1 execution
    }
    else if (parse_result!=0 && parse_result != -1) {
        fprintf(stderr, "Worker: unexpected parser result.\n");
        free(commands);
        finish_worker(WORKER_FAILED);
    }

    free(commands);
    finish_worker(WORKER_COMPLETE);
}

static void run_program_worker(const char *command) //replaces this process with the requested program. only rets by exiting on failure
{
    char line[MAX_SIZE];
    char *argv[MAX_SIZE];
    char *save = NULL;
    int argc = 0;

    memcpy(line, command, strlen(command)+1);
    for (char *t =strtok_r(line," \t",&save); t!=NULL && argc<MAX_SIZE-1; t=strtok_r(NULL," \t",&save)) {
        argv[argc++]=t; //split on whitespace into an argv array. last slot stays free for NULL terminator
    }
    argv[argc]=NULL;
    if (argc==0) 
        finish_worker(WORKER_FAILED);

    execv(argv[0],argv); //path contains '/', so no PATH search is needed

    if (errno==ENOENT)  //execv only returns on failure. report it on stderr, which the pipe forwards to the client
        fprintf(stderr, "Command not found: %s\n", argv[0]);
    else 
        fprintf(stderr, "Command execution failed: %s: %s\n", argv[0], strerror(errno));
    finish_worker(WORKER_FAILED);
}

int task_spawn(Task *task, pid_t *pid_out, int *out_fd)
{
    if (strlen(task->command)>=MAX_SIZE) { //must fit Phase 1 line buffer
        errno=EMSGSIZE;
        return -1;
    }

    //hold the log lock around pipe+fork. no other thread can be mid-print when the child copies stdio & no other thread's fork can inherit our pipe's write end
    log_lock();
    if (fflush(NULL)==EOF) { //flush so the child doesn't repeat buffered text
        log_unlock();
        return -1;
    }

    int cap[2];
    if (pipe(cap) == -1) {
        int e=errno;
        log_unlock();
        errno=e;
        return -1;
    }

    pid_t pid = fork();
    if (pid==-1) {
        int e=errno; //keep the fork error across the cleanup calls
        close(cap[0]);
        close(cap[1]);
        log_unlock();
        errno=e;
        return -1;
    }

    if (pid==0) {
        setpgid(0,0); //own process group: the scheduler signals -pgid
        prepare_worker_io(cap[0],cap[1]); //redirect i/o & close inherited fds first
        raise(SIGSTOP); //park here until the schedulers first SIGCONT
        if (task->type == TASK_PROGRAM) 
            run_program_worker(task->command);
        else run_command_worker(task->command);
        _exit(WORKER_FAILED);
    }

    close(cap[1]); //parent only reads: close the write end before unlocking
    log_unlock();
    setpgid(pid, pid); //also set from the parent (to avoid a race)

    //wait until child has actually stopped, so the scheduler can safely signal its group
    int status;
    while (waitpid(pid, &status, WUNTRACED) == -1) {
        if (errno != EINTR) {
            int e=errno;
            close(cap[0]);
            errno=e;
            return -1;
        }
    }
    if (!WIFSTOPPED(status)) { //child died during setup (it has been reaped)
        close(cap[0]);
        errno=EIO;
        return -1;
    }

    task->pgid = pid; //group id == pid because the child is its group leader
    *pid_out = pid;
    *out_fd = cap[0];
    return 0;
}

int task_stream(const ClientInfo *client, int out_fd, size_t *bytes_sent)
{
    //watch two descriptors at once: output pipe (data to forward) and the client socket (becomes readable when the client closes it, even while the task is stopped in the queue)
    struct pollfd fds[2] = { { out_fd, POLLIN, 0 }, { client->socket, POLLIN, 0 } };
    char buffer[4096];

    for (;;) {
        if (poll(fds,2,-1) == -1) { //-1 timeout: sleep until something happens
            if (errno==EINTR) 
                continue;
            return STREAM_ERROR;
        }

        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) { //socket event: either client closed or sent something
            char probe;
            ssize_t p = recv(client->socket, &probe, 1, MSG_PEEK | MSG_DONTWAIT); //MSG_PEEK looks at the next byte without consuming it, MSG_DONTWAIT makes it non-blocking
            if (p==0) //orderly close by the client
                return STREAM_CLIENT_GONE;
            if (p<0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                return STREAM_CLIENT_GONE; //connection reset or failed
            if (p>0)
                fds[1].events=0; //client sent extra data --stop watching it so poll() doesnt spin
        }

        if (fds[0].revents & (POLLIN | POLLHUP)) {
            ssize_t n = read(out_fd,buffer, sizeof buffer);
            if (n==0) 
                return STREAM_DONE; //every writer closed the pipe =task finished
            if (n<0) {
                if (errno==EINTR) 
                    continue;
                return STREAM_ERROR;
            }

            if (send_chunk(client->socket, buffer, (size_t)n) == -1) { //forward this chunk immediately so client sees output as it is produced
                return STREAM_CLIENT_GONE; //socket broken --treat as a disconnect
            }
            *bytes_sent += (size_t)n;
        }
    }
}

int task_reap(pid_t pid)
{
    int status;
    pid_t waited;
    do {
        waited=waitpid(pid,&status,0); //collect the exit status so no zombie remains
    } while (waited== -1 && errno==EINTR);

    if (waited == -1 || !WIFEXITED(status)) 
        return -1; //error or killed by a signal
    return WEXITSTATUS(status);
}

void task_kill(pid_t pid)
{
    //negative pid signals the whole process group. SIGKILL also terminates stopped processes.
    //called before task_reap() (an unreaped child keeps its pid from being reused)
    kill(-pid,SIGKILL);
}

int task_estimate_seconds(const Task *task)
{
    if (task->type ==TASK_COMMAND) 
        return SHELL_NO_ESTIMATE;
    return (int)((task->burst_ms+999)/1000); //round up to whole secs
}