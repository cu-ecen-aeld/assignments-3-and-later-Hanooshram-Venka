/*
*file name - aesdsocket.c
*Author - Hanooshram venkateswaran
*Attributions
* 1) Beej's Guide to Network Programming (https://beej.us/guide/bgnet/)
* 2) Linux Man Pages (http://man7.org/linux/man-pages/)
* 3) CU AESD Lecture Slides (A5)
* 4) AESD coursera lecture slides for A6
* 5) linked list implementation from FreeBSD queue.h implementation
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
#include <pthread.h> // for pthread_create and other posix threading library functions
#include <time.h>     // For the timestamp thread
#include "queue.h" // FreeBSD macro for singly linked lists(SLIST)
#include <sys/ioctl.h> // added for A9
#include "../aesd-char-driver/aesd_ioctl.h" // Added for A9, pointing to the driver directory

#define PORT "9000" //edited this block for A8
#define BUFFER_SIZE 1024

#define USE_AESD_CHAR_DEVICE 1

#ifdef USE_AESD_CHAR_DEVICE
    #define DATA_FILE "/dev/aesdchar"
#else
    #define DATA_FILE "/var/tmp/aesdsocketdata"
#endif

// Global variables for signal handling cleanup
int server_socket_fd = -1; //returns -1 as per assignment instructions
int client_socket_fd = -1;

// A6 edit here
//sig_atomic_t: to ensure read/write happens in one CPU instruction (prevents torn reads)
volatile sig_atomic_t shutdown_flag = 0; // Safe flag for the signal handler

// acts as a locking key here
pthread_mutex_t file_mutex; // protects the data file

// Defines the structure for thread data
// Attribution: Structure layout and singly linked list macro are from coursera lecture slides
typedef struct slist_data_s {
    pthread_t thread_id;  // Stores unique ID of the spawned thread
    int client_sockfd;  // thread will talk to this socket descriptor
    int thread_complete_flag; // 0 = running, 1 = finished and ready to join
    SLIST_ENTRY(slist_data_s) entries; //macro from queue.h, that automatically created the next pointer for the linked list
} slist_data_t;

// Initializes the head of the list (also a macro from queue.h)
SLIST_HEAD(slisthead, slist_data_s) head;
// A6 first major edit ends here


// Signal Handler, for SIGINT (Ctrl+C) and SIGTERM
void handle_signal(int sig) {  //edited for A6
    syslog(LOG_INFO, "Caught signal, exiting");
    shutdown_flag = 1;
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

// --- THREAD FUNCTION --- A6 edit start for threading
void *connection_handler(void *thread_param) { //runs concurrently for every new client connection
    // Cast the generic pointer back to our struct
    slist_data_t *thread_data = (slist_data_t *)thread_param;
    
    char temp_buffer[BUFFER_SIZE];
    char *packet_buffer = NULL;
    size_t current_len = 0;
    ssize_t bytes_received;

    // RECEIVE DATA
    while ((bytes_received = recv(thread_data->client_sockfd, temp_buffer, BUFFER_SIZE, 0)) > 0) {
        char *new_ptr = realloc(packet_buffer, current_len + bytes_received + 1);
        if (!new_ptr) {
            perror("realloc failed");
            free(packet_buffer);
            close(thread_data->client_sockfd);
            thread_data->thread_complete_flag = 1;
            return thread_param;
        }
        packet_buffer = new_ptr;
        memcpy(packet_buffer + current_len, temp_buffer, bytes_received);
        current_len += bytes_received;
        packet_buffer[current_len] = '\0';

        if (memchr(temp_buffer, '\n', bytes_received) != NULL) {
            break; // Packet complete (newline found)
        }
    }

// Added for A9: To check for the custom ioctl seek command
    struct aesd_seekto seekto;
    const char *ioctl_cmd = "AESDCHAR_IOCSEEKTO:";
    bool is_ioctl = false;

    // Checks if the packet string starts with  magic command
    if (packet_buffer != NULL && strncmp(packet_buffer, ioctl_cmd, strlen(ioctl_cmd)) == 0) {
        // Extracts the X and Y variables into the seekto struct
        if (sscanf(packet_buffer, "AESDCHAR_IOCSEEKTO:%u,%u", &seekto.write_cmd, &seekto.write_cmd_offset) == 2) {
            is_ioctl = true;
        }
    }

    if (is_ioctl) {
        // IOCTL SEEK PATH
        // Open file once for both ioctl and reading
        int file_fd = open(DATA_FILE, O_RDONLY);
        if (file_fd != -1) {
            // Send the seek parameters down to the custom driver
            if (ioctl(file_fd, AESDCHAR_IOCSEEKTO, &seekto) != 0) {
                syslog(LOG_ERR, "ioctl AESDCHAR_IOCSEEKTO failed");
            } else {
                // Reads from file and sends back using the same file descriptor
                char send_buffer[BUFFER_SIZE];
                ssize_t bytes_read;
                while ((bytes_read = read(file_fd, send_buffer, BUFFER_SIZE)) > 0) {
                    send(thread_data->client_sockfd, send_buffer, bytes_read, 0);
                }
            }
            close(file_fd);
        }
    } else {
        //  Normal WRITE/READ path
        //  Writes To File (MUTEX PROTECTED) process
        if (packet_buffer) {
            pthread_mutex_lock(&file_mutex);

            int file_fd = open(DATA_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (file_fd != -1) {
                write(file_fd, packet_buffer, current_len);
                close(file_fd);
            }

            pthread_mutex_unlock(&file_mutex);
        }

        // Reads from file and send back (MUTEX PROTECTED)
        pthread_mutex_lock(&file_mutex);

        int file_fd = open(DATA_FILE, O_RDONLY);
        if (file_fd != -1) {
            char send_buffer[BUFFER_SIZE];
            ssize_t bytes_read;
            while ((bytes_read = read(file_fd, send_buffer, BUFFER_SIZE)) > 0) {
                send(thread_data->client_sockfd, send_buffer, bytes_read, 0);
            }
            close(file_fd);
        }

        pthread_mutex_unlock(&file_mutex);
    }

    // Frees the packet buffer regardless of which path was taken
    if (packet_buffer) {
        free(packet_buffer);
    }

    //  Write To File (MUTEX PROTECTED) process
//    if (packet_buffer) {
  //      pthread_mutex_lock(&file_mutex); // Grabs the key, and blocks any other thread from accessing the file 
        
    //    int file_fd = open(DATA_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
      //  if (file_fd != -1) {
        //    write(file_fd, packet_buffer, current_len);
   //         close(file_fd); //to close the file before unlocking
    //    }
        
     //   pthread_mutex_unlock(&file_mutex); // Gives it back, by allowing the next waiting thread to access the file
      //  free(packet_buffer);
  //  }

    // READ FROM FILE AND SEND BACK (MUTEX PROTECTED) 
  //  pthread_mutex_lock(&file_mutex); // Grab the key and locks again
    
//    int file_fd = open(DATA_FILE, O_RDONLY);
//    if (file_fd != -1) {
 //       char send_buffer[BUFFER_SIZE];
  //      ssize_t bytes_read;
   //     while ((bytes_read = read(file_fd, send_buffer, BUFFER_SIZE)) > 0) {
    //        send(thread_data->client_sockfd, send_buffer, bytes_read, 0);
     //   }
     //   close(file_fd);
  //  }
    
  //  pthread_mutex_unlock(&file_mutex); // Give it back (key), unlocks


    // CLEANUP process
    close(thread_data->client_sockfd); //closes clients connection
    thread_data->thread_complete_flag = 1; // sets flag to 1, safe to call pthread_join
    
    return thread_param;
} //A6 edit ends for threading

// --- TIMESTAMP THREAD FUNCTION --- A6 time stamp edit
// This is a background thread, that appends the current time every 10 seconds
void *timestamp_handler(void *arg) {
    while (!shutdown_flag) {
        //  sleep in 1-second increments to exit quickly if a signal arrives.
        // If sleep(10), the program would hang for up to 10 seconds on exit.
        for (int i = 0; i < 10 && !shutdown_flag; i++) {
            sleep(1);
        }
        
        if (shutdown_flag) break; // exits ASAP if a signal was caught

        // Get time and format it to RFC 2822
        time_t t;
        struct tm *tmp;
        char time_str[100];
        
        time(&t);
        tmp = localtime(&t);
        
        // strftime formats time as per assignment instruction with RFC 2822 standard
        strftime(time_str, sizeof(time_str), "timestamp:%a, %d %b %Y %T %z\n", tmp);

        // WRITE TIMESTAMP TO FILE (MUTEX PROTECTED) 
        pthread_mutex_lock(&file_mutex); // Grab the key, locks the mutex (to not write the timestamp in the middle of a clients packet
        
        int file_fd = open(DATA_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (file_fd != -1) {
            write(file_fd, time_str, strlen(time_str));
            close(file_fd);
        }
        
        pthread_mutex_unlock(&file_mutex); // Give it back, unlocks mutex
    }
    return NULL;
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
// Ignores SIGPIPE to prevent silent crashes when clients disconnect early
// allows the thread to exit gracefully
    signal(SIGPIPE, SIG_IGN);
    //  Socket Setup (attribution - using getaddrinfo from AESD coursera lecture slides)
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

    // Listening process - if listen fails, need to exit
    if (listen(server_socket_fd, 10) == -1) {
        perror("listen");
        return -1;
    }

    //A6 edit here - Initializes the Linked List head and Mutex
    SLIST_INIT(&head);
    pthread_mutex_init(&file_mutex, NULL);

    // A8 edit - Starts the Timestamp Thread
#ifndef USE_AESD_CHAR_DEVICE
    pthread_t timer_thread;
    // Only create the thread if using the regular text file
    pthread_create(&timer_thread, NULL, timestamp_handler, NULL);
#endif

    // Main Accept Loop Variables
    struct sockaddr_storage their_addr; 
    socklen_t sin_size;
    char s[INET6_ADDRSTRLEN];
    
   
    slist_data_t *curr = NULL;
    slist_data_t *temp = NULL;

// --- MAIN ACCEPT LOOP ---
    // Replaced while(1) with while(!shutdown_flag) - to break the loop
    while (!shutdown_flag) {
        sin_size = sizeof their_addr;
        client_socket_fd = accept(server_socket_fd, (struct sockaddr *)&their_addr, &sin_size);

        if (client_socket_fd == -1) {
            // If the signal handler sets the flag, accept() gets interrupted (EINTR)
            if (errno == EINTR) {
                break; 
            }
            perror("accept");
            continue;
        }

        // Logs connection
        inet_ntop(their_addr.ss_family, get_in_addr((struct sockaddr *)&their_addr), s, sizeof s);
        syslog(LOG_INFO, "Accepted connection from %s", s);

        // --- ALLOCATE NEW NODE ---
        // allocate memory(dynamic) for the new threads' state on the heap
        slist_data_t *new_node = malloc(sizeof(slist_data_t));
        new_node->client_sockfd = client_socket_fd;
        new_node->thread_complete_flag = 0; //initializes as running

        // --- CREATE WORKER THREAD ---
        // creates the thread, points to connection_handler, passes the new_node as the argument
        pthread_create(&(new_node->thread_id), NULL, connection_handler, new_node);

        // --- INSERT INTO LINKED LIST ---
        // attribution - SLIST insertion logic from AESD coursera lecture slides
        SLIST_INSERT_HEAD(&head, new_node, entries);

        // --- CHECK FOR COMPLETED THREADS (CLEANUP) ---
        // using _SAFE here, as it involves node deletion
        SLIST_FOREACH_SAFE(curr, &head, entries, temp) {
            if (curr->thread_complete_flag == 1) {
                pthread_join(curr->thread_id, NULL); // Wait for it to fully close
                SLIST_REMOVE(&head, curr, slist_data_s, entries); // Remove from list
                free(curr); // Free the memory to prevent Valgrind leaks
            }
        }
    }

// --- GRACEFUL SHUTDOWN CLEANUP ---
    syslog(LOG_INFO, "Performing graceful shutdown...");

    //  RELEASE THE PORT IMMEDIATELY
    // added this to prevent a valgrind based restart error 
    // rapidly restarts the server for the Valgrind test.
    if (server_socket_fd != -1) {
        close(server_socket_fd);
        server_socket_fd = -1; 
    }

#ifndef USE_AESD_CHAR_DEVICE //A8 edit
    // Wait for the timer thread to finish
    pthread_join(timer_thread, NULL);
#endif

    // Wait for any remaining worker threads
    SLIST_FOREACH_SAFE(curr, &head, entries, temp) { // loops through threads that were still processing clients
        pthread_join(curr->thread_id, NULL);
        SLIST_REMOVE(&head, curr, slist_data_s, entries);
        free(curr);
    }

    // Destroy mutex and cleanup file
    pthread_mutex_destroy(&file_mutex);
#ifndef USE_AESD_CHAR_DEVICE
    remove(DATA_FILE);
#endif
    closelog();

    return 0;
}
