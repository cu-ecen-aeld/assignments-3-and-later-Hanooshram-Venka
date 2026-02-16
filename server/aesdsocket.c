/*
*file name - aesdsocket.c
*Author - Hanooshram venkateswaran
*Attributions
* 1) Beej's Guide to Network Programming (https://beej.us/guide/bgnet/)
* 2) Linux Man Pages (http://man7.org/linux/man-pages/)
* 3) CU AESD Lecture Slides
*
*
*/



#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <errno.h>
#include <stdbool.h> // Added for boolean


#define PORT "9000"
#define DATA_FILE "/var/tmp/aesdsocketdata"//appends to this file as per spec
#define BUFFER_SIZE 1024

// Global variables for signal handling cleanup
int server_socket_fd = -1; //returns -1 as per assignment instructions
int client_socket_fd = -1;

// Signal Handler, for SIGINT (Ctrl+C) and SIGTERM
void handle_signal(int sig) {
    syslog(LOG_INFO, "Caught signal, exiting");

    // Cleanup sockets
    if (server_socket_fd != -1) {
        close(server_socket_fd);
    }
    if (client_socket_fd != -1) {
        close(client_socket_fd);
    }

    // Deletes the file
    remove(DATA_FILE);

    closelog();
    exit(0);
}

// function to get IP address (IPv4 or IPv6) for logging
void *get_in_addr(struct sockaddr *sa) {
    if (sa->sa_family == AF_INET) {
        return &(((struct sockaddr_in*)sa)->sin_addr);
    }
    return &(((struct sockaddr_in6*)sa)->sin6_addr);
}

// --- Daemonize ---
void make_daemon() {
    pid_t pid;

    // Forks off the parent process
    pid = fork();
    if (pid < 0) exit(EXIT_FAILURE);
    if (pid > 0) exit(EXIT_SUCCESS); // Parent exits, child continues

    //  Creates a new SID for the child process
    if (setsid() < 0) exit(EXIT_FAILURE);

    //  Changes the current working directory
    if (chdir("/") < 0) exit(EXIT_FAILURE);

    //  Redirects standard files to /dev/null
    close(STDIN_FILENO);
    close(STDOUT_FILENO);
    close(STDERR_FILENO);

    open("/dev/null", O_RDONLY); // 0 (stdin)
    open("/dev/null", O_WRONLY); // 1 (stdout)
    open("/dev/null", O_WRONLY); // 2 (stderr)
}



int main(int argc, char *argv[]) {

// Checks for Daemon argument
    bool daemon_mode = false;
    if (argc > 1 && strcmp(argv[1], "-d") == 0) {
        daemon_mode = true;
    }

    //  Setup Syslog
    openlog("aesdsocket", LOG_PID, LOG_USER);

    // Register Signal Handlers
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    if (sigaction(SIGINT, &sa, NULL) != 0 || sigaction(SIGTERM, &sa, NULL) != 0) {
        perror("Signal setup failed");
        return -1;
    }

    //  Socket Setup (attribution - using getaddrinfo from lecture slides)
    struct addrinfo hints, *servinfo, *p;
    int yes = 1;
    int status;

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;    // IPv4 or IPv6
    hints.ai_socktype = SOCK_STREAM;// TCP Stream
    hints.ai_flags = AI_PASSIVE;    // Use my IP

    if ((status = getaddrinfo(NULL, PORT, &hints, &servinfo)) != 0) {
        fprintf(stderr, "getaddrinfo error: %s\n", gai_strerror(status));
        return -1;
    }

 
  // Loops through results and binds to the first one  
  // Reference: Logic used from Beej's Guide and AESD Lecture Slides
  // Iterates through the linked list of results to bind to the first available socket 
  for (p = servinfo; p != NULL; p = p->ai_next) {
        if ((server_socket_fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol)) == -1) {
            perror("server: socket");
            continue;
        }

        // for reusing the port if restarted quickly (reference - taken this from assignment tips, from lecture slides)
        if (setsockopt(server_socket_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(int)) == -1) {
            perror("setsockopt");
            exit(1);
        }

        if (bind(server_socket_fd, p->ai_addr, p->ai_addrlen) == -1) {
            close(server_socket_fd);
            perror("server: bind");
            continue;
        }
        break;
    }

    freeaddrinfo(servinfo); // first structure completed

    if (p == NULL) {
        fprintf(stderr, "server: failed to bind\n");
        return -1;
    }

// --- DAEMON MODE START ---
    // to fork after ensuring it can bind to port 9000 - from spec
    if (daemon_mode) {
        make_daemon();
    }
    // --- DAEMON MODE END ---


    // Listening process
    if (listen(server_socket_fd, 10) == -1) {
        perror("listen");
        return -1;
    }

    // Main Accept Loop
    struct sockaddr_storage their_addr; // connectors' address information
    socklen_t sin_size;
    char s[INET6_ADDRSTRLEN];

    while (1) {
        sin_size = sizeof their_addr;
        client_socket_fd = accept(server_socket_fd, (struct sockaddr *)&their_addr, &sin_size);
        if (client_socket_fd == -1) {
            perror("accept");
            continue; //will Try again
        }

        // Logs connection
        inet_ntop(their_addr.ss_family, get_in_addr((struct sockaddr *)&their_addr), s, sizeof s);
        syslog(LOG_INFO, "Accepted connection from %s", s);

        // --- RECEIVE DATA ---
        // malloc/realloc because line length is not known
        char *packet_buffer = NULL;
        size_t current_len = 0;
        char temp_buffer[BUFFER_SIZE];
        ssize_t bytes_received;

        // Loops until a newline is found
        while ((bytes_received = recv(client_socket_fd, temp_buffer, BUFFER_SIZE, 0)) > 0) {
            // Extends buffer
            char *new_ptr = realloc(packet_buffer, current_len + bytes_received + 1);
            if (!new_ptr) {
                perror("realloc failed");
                free(packet_buffer);
                close(client_socket_fd);
                return -1;
            }
            packet_buffer = new_ptr;

            // Appends new data
            memcpy(packet_buffer + current_len, temp_buffer, bytes_received);
            current_len += bytes_received;
            packet_buffer[current_len] = '\0'; // Null terminate safely

            // Checks for newline
            if (memchr(temp_buffer, '\n', bytes_received) != NULL) {
                break; // Packet complete
            }
        }

        // --- WRITE TO FILE ---
        if (packet_buffer) {
            int file_fd = open(DATA_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (file_fd == -1) {
                syslog(LOG_ERR, "Could not open file for writing");
            } else {
                write(file_fd, packet_buffer, current_len);
                close(file_fd);
            }
            free(packet_buffer);
        }

        // --- READ FROM FILE AND SEND BACK ---
        int file_fd = open(DATA_FILE, O_RDONLY);
        if (file_fd != -1) {
            char send_buffer[BUFFER_SIZE];
            ssize_t bytes_read;
            while ((bytes_read = read(file_fd, send_buffer, BUFFER_SIZE)) > 0) {
                send(client_socket_fd, send_buffer, bytes_read, 0);
            }
            close(file_fd);
        }

        // Closes the connection
        syslog(LOG_INFO, "Closed connection from %s", s);
        close(client_socket_fd);
        client_socket_fd = -1;
    }

    return 0;
}
