#ifndef CLIENT_SESSION_H
#define CLIENT_SESSION_H

//thread entry point for one connected client. arg is the client's heap-allocated ClientInfo, which this thread owns and frees. 
//runs until the client exits or disconnect
void *client_session(void *arg);

#endif