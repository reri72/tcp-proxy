#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <errno.h>
#include <signal.h>
#include <netinet/in.h>

#include "net.h"
#include "proxy.h"
#include "event_loop.h"

static void print_usage(void)
{
    fprintf(stderr,  "Usage:\n"
                    "   [-l listen port] \n"
                    "   [-i target ip] \n"
                    "   [-p target port] \n"
                    "   [-h]\n");
}

static int parse_port(const char *str, int *output)
{
    errno = 0;
    char *end = NULL;
    long val = strtol(str, &end, 10);

    if (errno != 0 || end == str || *end != '\0' || val <= 0 || val > 65535)
        return -1;

    *output = (int)val;
    return 0;
}

static int parse_args(int argc, char *argv[],
                        int *listen_port, const char **target_ip, int *target_port)
{
    int opt;

    *listen_port = PORT;
    *target_ip = TARGET_IP;
    *target_port = TARGET_PORT;

    while ((opt = getopt(argc, argv, "l:i:p:h")) != -1)
    {
        switch (opt)
        {
            case 'l':
                if (parse_port(optarg, listen_port) < 0)
                {
                    fprintf(stderr, "invalid listen port: %s\n", optarg);
                    return -1;
                }
                break;

            case 'i':
                if (optarg[0] == '\0')
                {
                    fprintf(stderr, "invalid target ip\n");
                    return -1;
                }
                *target_ip = optarg;
                break;

            case 'p':
                if (parse_port(optarg, target_port) < 0)
                {
                    fprintf(stderr, "invalid target port: %s\n", optarg);
                    return -1;
                }
                break;

            case 'h':
                print_usage();
                exit(0);

            default:
                print_usage();
                return -1;
        }
    }

    return 0;
}

int main(int argc, char *argv[])
{
    int listen_port = 0;
    const char *target_ip = TARGET_IP;
    int target_port = 0;
    int server_fd = -1, epoll_fd = -1;

    if (parse_args(argc, argv, &listen_port, &target_ip, &target_port) == -1)
        return -1;

    if (setup_signals() == -1)
    {
        exit(EXIT_FAILURE);
    }

    if (set_socket(&server_fd, listen_port) == -1)
    {
        exit(EXIT_FAILURE);
    }

    if (set_epoll(&epoll_fd, server_fd) == -1)
    {
        close(server_fd);
        exit(EXIT_FAILURE);
    }

    printf("\033[36mlightweight proxy started {%d}\033[0m\n", listen_port);

    int res = run_event_loop(epoll_fd, server_fd, target_ip, target_port);

    close(server_fd);
    server_fd = -1;

    close(epoll_fd);
    epoll_fd = -1;

    printf("\033[36mserver closed\033[0m\n");

    return (res == 0) ? EXIT_SUCCESS : EXIT_FAILURE;

    return 0;
}