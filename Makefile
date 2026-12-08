CC = gcc
CFLAGS = -Wall -Wextra -g -pthread

LDFLAGS = -pthread
SHELL_OBJS = myshell.o parser.o executor.o
CLIENT_OBJS = client.o protocol.o
SERVER_OBJS = server.o client_session.o request.o remote_executor.o scheduler.o parser.o executor.o protocol.o log.o

# link the object files into the final executable
all: myshell client server demo

myshell: $(SHELL_OBJS)
	$(CC) $(CFLAGS) -o myshell $(SHELL_OBJS) $(LDFLAGS)

client: $(CLIENT_OBJS)
	$(CC) $(CFLAGS) -o client $(CLIENT_OBJS) $(LDFLAGS)

server: $(SERVER_OBJS)
	$(CC) $(CFLAGS) -o server $(SERVER_OBJS) $(LDFLAGS)

demo: demo.o
	$(CC) $(CFLAGS) -o demo demo.o $(LDFLAGS)

#each object file is rebuilt only when unsaved changes are made
myshell.o: myshell.c parser.h executor.h
	$(CC) $(CFLAGS) -c myshell.c

parser.o: parser.c parser.h
	$(CC) $(CFLAGS) -c parser.c

executor.o: executor.c executor.h parser.h
	$(CC) $(CFLAGS) -c executor.c

client.o: client.c protocol.h
	$(CC) $(CFLAGS) -c client.c

protocol.o: protocol.c protocol.h
	$(CC) $(CFLAGS) -c protocol.c

server.o: server.c client_session.h scheduler.h parser.h protocol.h log.h
	$(CC) $(CFLAGS) -c server.c

client_session.o: client_session.c client_session.h request.h remote_executor.h scheduler.h log.h parser.h protocol.h
	$(CC) $(CFLAGS) -c client_session.c

request.o: request.c request.h scheduler.h parser.h
	$(CC) $(CFLAGS) -c request.c

remote_executor.o: remote_executor.c remote_executor.h scheduler.h log.h parser.h executor.h protocol.h
	$(CC) $(CFLAGS) -c remote_executor.c

scheduler.o: scheduler.c scheduler.h parser.h log.h
	$(CC) $(CFLAGS) -c scheduler.c

log.o: log.c log.h
	$(CC) $(CFLAGS) -c log.c

demo.o: demo.c
	$(CC) $(CFLAGS) -c demo.c
	



clean:
	rm -f myshell.o parser.o executor.o client.o protocol.o demo.o
	rm -f server.o client_session.o request.o remote_executor.o scheduler.o log.o
	rm -f myshell client server demo

.PHONY: all clean

