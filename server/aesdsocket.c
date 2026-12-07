#define _DEFAULT_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <fcntl.h>

#define PORT 9000
#define DATA_FILE "/var/tmp/aesdsocketdata"
#define BUFFER_SIZE 4096

static volatile sig_atomic_t stop_requested;

static void handle_signal(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static int install_signal_handlers(void)
{
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_handler = handle_signal;
    sigemptyset(&action.sa_mask);

    if (sigaction(SIGINT, &action, NULL) == -1 ||
        sigaction(SIGTERM, &action, NULL) == -1) {
        return -1;
    }

    action.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &action, NULL) == -1) {
        return -1;
    }

    return 0;
}

static int write_all(int fd, const void *buffer, size_t length)
{
    const char *position = buffer;

    while (length > 0) {
        ssize_t written = write(fd, position, length);

        if (written == -1) {
            if (errno == EINTR && !stop_requested) {
                continue;
            }
            return -1;
        }

        if (written == 0) {
            errno = EIO;
            return -1;
        }

        position += written;
        length -= (size_t)written;
    }

    return 0;
}

static int send_all(int client_fd, const void *buffer, size_t length)
{
    const char *position = buffer;

    while (length > 0) {
        ssize_t sent = send(client_fd, position, length, MSG_NOSIGNAL);

        if (sent == -1) {
            if (errno == EINTR && !stop_requested) {
                continue;
            }
            return -1;
        }

        if (sent == 0) {
            errno = EPIPE;
            return -1;
        }

        position += sent;
        length -= (size_t)sent;
    }

    return 0;
}

static int send_file_contents(int client_fd)
{
    char buffer[BUFFER_SIZE];
    int file_fd = open(DATA_FILE, O_RDONLY);

    if (file_fd == -1) {
        syslog(LOG_ERR, "Could not open data file for reading: %s",
               strerror(errno));
        return -1;
    }

    for (;;) {
        ssize_t bytes_read = read(file_fd, buffer, sizeof(buffer));

        if (bytes_read == 0) {
            break;
        }

        if (bytes_read == -1) {
            if (errno == EINTR && !stop_requested) {
                continue;
            }
            syslog(LOG_ERR, "Could not read data file: %s", strerror(errno));
            close(file_fd);
            return -1;
        }

        if (send_all(client_fd, buffer, (size_t)bytes_read) == -1) {
            syslog(LOG_ERR, "Could not send data to client: %s",
                   strerror(errno));
            close(file_fd);
            return -1;
        }
    }

    close(file_fd);
    return 0;
}

static int handle_client(int client_fd, int data_fd)
{
    char buffer[BUFFER_SIZE];

    while (!stop_requested) {
        ssize_t bytes_received = recv(client_fd, buffer, sizeof(buffer), 0);

        if (bytes_received == 0) {
            return 0;
        }

        if (bytes_received == -1) {
            if (errno == EINTR && !stop_requested) {
                continue;
            }
            if (!stop_requested) {
                syslog(LOG_ERR, "Could not receive client data: %s",
                       strerror(errno));
            }
            return -1;
        }

        size_t length = (size_t)bytes_received;
        char *newline = memchr(buffer, '\n', length);
        size_t bytes_to_write = newline == NULL
                                    ? length
                                    : (size_t)(newline - buffer) + 1;

        if (write_all(data_fd, buffer, bytes_to_write) == -1) {
            syslog(LOG_ERR, "Could not append to data file: %s",
                   strerror(errno));
            return -1;
        }

        if (newline != NULL) {
            return send_file_contents(client_fd);
        }
    }

    return 0;
}

int main(int argc, char *argv[])
{
    bool daemon_mode = false;
    int option;

    while ((option = getopt(argc, argv, "d")) != -1) {
        if (option == 'd') {
            daemon_mode = true;
        } else {
            fprintf(stderr, "Usage: %s [-d]\n", argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (optind != argc) {
        fprintf(stderr, "Usage: %s [-d]\n", argv[0]);
        return EXIT_FAILURE;
    }

    if (daemon_mode && daemon(0, 0) == -1) {
        perror("daemon");
        return EXIT_FAILURE;
    }

    openlog("aesdsocket", LOG_PID, LOG_USER);

    int server_fd = -1;
    int data_fd = -1;
    int exit_status = EXIT_FAILURE;
    bool data_file_opened = false;

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd == -1) {
        syslog(LOG_ERR, "Could not create socket: %s", strerror(errno));
        goto cleanup;
    }

    int reuse_address = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &reuse_address,
                   sizeof(reuse_address)) == -1) {
        syslog(LOG_ERR, "Could not set socket options: %s", strerror(errno));
        goto cleanup;
    }

    struct sockaddr_in server_address;
    memset(&server_address, 0, sizeof(server_address));
    server_address.sin_family = AF_INET;
    server_address.sin_addr.s_addr = htonl(INADDR_ANY);
    server_address.sin_port = htons(PORT);

    if (bind(server_fd, (struct sockaddr *)&server_address,
             sizeof(server_address)) == -1) {
        syslog(LOG_ERR, "Could not bind to port %d: %s", PORT,
               strerror(errno));
        goto cleanup;
    }

    if (unlink(DATA_FILE) == -1 && errno != ENOENT) {
        syslog(LOG_ERR, "Could not remove old data file: %s", strerror(errno));
        goto cleanup;
    }

    data_fd = open(DATA_FILE, O_CREAT | O_WRONLY | O_APPEND, 0644);
    if (data_fd == -1) {
        syslog(LOG_ERR, "Could not open data file: %s", strerror(errno));
        goto cleanup;
    }
    data_file_opened = true;

    if (listen(server_fd, 10) == -1) {
        syslog(LOG_ERR, "Could not listen on socket: %s", strerror(errno));
        goto cleanup;
    }

    if (install_signal_handlers() == -1) {
        syslog(LOG_ERR, "Could not install signal handlers: %s",
               strerror(errno));
        goto cleanup;
    }

    exit_status = EXIT_SUCCESS;

    while (!stop_requested) {
        struct sockaddr_in client_address;
        socklen_t client_address_length = sizeof(client_address);

        int client_fd = accept(server_fd,
                               (struct sockaddr *)&client_address,
                               &client_address_length);

        if (client_fd == -1) {
            if (errno == EINTR && stop_requested) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            syslog(LOG_ERR, "Could not accept client: %s", strerror(errno));
            exit_status = EXIT_FAILURE;
            break;
        }

        char client_ip[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &client_address.sin_addr, client_ip,
                      sizeof(client_ip)) == NULL) {
            snprintf(client_ip, sizeof(client_ip), "unknown");
        }

        syslog(LOG_INFO, "Accepted connection from %s", client_ip);
        handle_client(client_fd, data_fd);
        close(client_fd);
    }

cleanup:
    if (server_fd != -1) {
        close(server_fd);
    }

    if (data_fd != -1) {
        close(data_fd);
    }

    if (data_file_opened && unlink(DATA_FILE) == -1 && errno != ENOENT) {
        syslog(LOG_ERR, "Could not remove data file: %s", strerror(errno));
        exit_status = EXIT_FAILURE;
    }

    syslog(LOG_INFO, "Server exiting");
    closelog();
    return exit_status;
}
