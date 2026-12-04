#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "event_loop.h"
#include "net.h"
#include "proxy.h"

static volatile sig_atomic_t running = 1;

static int *peer_fds = NULL;
static int max_fd = 0;

/**
 * @brief 시그널 처리 함수
 * 
 * @param sig 
 */
static void sighandle(int sig)
{
    (void)sig;
    running = 0;
}

/**
 * @brief 처리 시그널 설정
 * 
 * @return 성공 시 0, 실패 시 -1
 */
int setup_signals(void)
{
    struct sigaction sa = {0};

    sa.sa_handler = sighandle;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGINT, &sa, NULL) < 0)
    {
        perror("sigaction (SIGINT)");
        return -1;
    }

    if (sigaction(SIGTERM, &sa, NULL) < 0)
    {
        perror("sigaction (SIGTERM)");
        return -1;
    }

    signal(SIGPIPE, SIG_IGN);       // write 에러 방어

    return 0;
}


/**
 * @brief fd 최대 한도 결정
 * 
 * @param configure_maxfd 
 * @param output 
 * @return int 
 */
static int get_maxfd(int configure_maxfd, int *output)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) < 0)
    {
        perror("getrlimit");
        return -1;
    }

    rlim_t limit = (rlim_t)configure_maxfd;

    if (rl.rlim_cur != RLIM_INFINITY)
    {
        rlim_t half = rl.rlim_cur / 2;
        if (half < limit)
            limit = half;
    }

    if (limit < 16)
    {
        fprintf(stderr, "RLIMIT_NOFILE too low (soft=%llu)\n",
                (unsigned long long)rl.rlim_cur);
        return -1;
    }

    if (limit > (rlim_t)INT_MAX)
        limit = (rlim_t)INT_MAX;

    *output = (int)limit;

    fprintf(stdout, "soft=%llu, hard=%llu, max_fd=%d\n",
                    (unsigned long long)rl.rlim_cur,
                    (unsigned long long)rl.rlim_max,
                    *output);

    return 0;
}


/**
 * @brief epoll fd 생성 후 메인소켓 fd 를 등록
 * 
 * @param epfd 
 * @param servfd 
 * @return 성공 시 0, 실패 시 -1
 */
int set_epoll(int *epfd, int servfd)
{
    struct epoll_event ev = {0};

    int efd = epoll_create1(0);
    if (efd < 0)
    {
        perror("epoll_create1");
        return -1;
    }

    ev.events = EPOLLIN | EPOLLERR | EPOLLHUP | EPOLLET;  // 엣지트리거모드
    ev.data.fd = servfd;
    if (epoll_ctl(efd, EPOLL_CTL_ADD, servfd, &ev) < 0)
    {
        perror("server epoll_ctl");
        close(efd);
        return -1;
    }

    *epfd = efd;

    return 0;
}


/**
 * @brief epoll 감시 대상으로 양측 fd 등록
 * 
 * @param epfd 
 * @param fd 
 * @return 성공 시 0, 실패 시 -1 
 */
static int add_epoll_fd(int epfd, int fd)
{
    struct epoll_event ev = {0};
    ev.events = EPOLLIN | EPOLLERR | EPOLLHUP | EPOLLET;
    ev.data.fd = fd;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) < 0)
    {
        perror("epoll_ctl ADD");
        return -1;
    }
    return 0;
}

/**
 * @brief 양측 fd를 epoll 감시 대상에서 제거하고 연결 해제
 * 
 * @param epfd 
 * @param fd1 
 * @param fd2 
 */
static void close_pair(int epfd, int fd1, int fd2)
{
    if (fd1 >= 0 && fd1 < max_fd)
    {
        peer_fds[fd1] = -1;
        epoll_ctl(epfd, EPOLL_CTL_DEL, fd1, NULL);
        close(fd1);
    }

    if (fd2 >= 0 && fd2 < max_fd)
    {
        peer_fds[fd2] = -1;
        epoll_ctl(epfd, EPOLL_CTL_DEL, fd2, NULL);
        close(fd2);
    }
}

/**
 * @brief 모든 peer 연결을 닫음
 * 
 * @param epfd
 */
static void close_all_peers(int epfd)
{
    if (!peer_fds || max_fd <= 0)
        return;

    for (int i = 0; i < max_fd; i++)
    {
        int pair = peer_fds[i];
        if (pair >= 0)
            close_pair(epfd, i, pair);
    }
}


/**
 * @brief 메인 루프
 * 
 * @param epfd 
 * @param servfd 
 * @return 정상 종료 시 0, 비정상 종료 시 -1
 */
int run_event_loop(int epfd, int servfd, const char *target_ip, int target_port)
{
    struct epoll_event events[MAX_EVENTS];

    if (get_maxfd(MAX_FD, &max_fd) < 0)
        return -1;
    
    peer_fds = malloc((size_t)max_fd * sizeof(int));
    if (!peer_fds)
    {
        perror("malloc");
        max_fd = 0;
        return -1;
    }

    // 초기화
    for (int i = 0; i < max_fd; i++)
        peer_fds[i] = -1;

    while (running)
    {
        // 할 일 있나 없나 무한 대기
        int nfds = epoll_wait(epfd, events, MAX_EVENTS, -1);
        if (nfds < 0)
        {
            if (errno == EINTR)
                continue;

            perror("epoll_wait");
            return -1;
        }

        // 이벤트 발생 개수 순회
        for (int i = 0; i < nfds; i++)
        {
            int fd = events[i].data.fd;
            uint32_t ev_flags = events[i].events;

            // 리스닝 소켓
            if (fd == servfd)
            {
                if (ev_flags & (EPOLLERR | EPOLLHUP))
                {
                    fprintf(stderr, "server error (fd:%d)\n", servfd);
                    return -1;
                }

                while (1)
                {
                    struct sockaddr_in cli_addr;
                    socklen_t cli_len = sizeof(cli_addr);
                    
                    // 새로운 client 받기
                    int cli_fd = accept(servfd, (struct sockaddr *)&cli_addr, &cli_len);
                    if (cli_fd < 0)
                    {
                        // ET+논블로킹 => 쌓인 연결 모두 꺼내기
                        /*
                            EWOULDBLOCK 와 EAGAIN 는 사실상 같은 뜻 (다시 시도)
                            논블로킹이기 때문에 대기열이 비어 있을 때 accept를 호출하면 즉시 -1 리턴
                                => errno를 EAGAIN으로 설정
                        */

                        if (errno == EAGAIN || errno == EWOULDBLOCK)
                        {
                            // 대기 중인 모든 연결 수락 완료
                            break;
                        }
                        perror("accept");
                        break;
                    }

                    if (cli_fd >= max_fd)
                    {
                        fprintf(stderr, "client (%d) exceeds max_fd(%d) \n", cli_fd, max_fd);
                        close(cli_fd);
                        continue;
                    }

                    if (set_nonb(cli_fd) < 0)
                    {
                         close(cli_fd);
                         continue;
                    }

                    int backend_fd = connect_backend(target_ip, target_port);
                    if (backend_fd < 0)
                    {
                        close(cli_fd);
                        continue;
                    }

                    if (backend_fd >= max_fd)
                    {
                        fprintf(stderr, "backend (%d) exceeds max_fd(%d) \n", backend_fd, max_fd);
                        close(cli_fd);
                        close(backend_fd);
                        continue;
                    }

                    if (add_epoll_fd(epfd, cli_fd) < 0 || add_epoll_fd(epfd, backend_fd) < 0)
                    {
                        close_pair(epfd, cli_fd, backend_fd);
                        continue;
                    }

                    peer_fds[cli_fd] = backend_fd;
                    peer_fds[backend_fd] = cli_fd;

                    char cliip[INET_ADDRSTRLEN] = {0};
                    inet_ntop(AF_INET, &cli_addr.sin_addr, cliip, sizeof(cliip));
                    printf("peer connected: client fd=%d (%s:%d) <-> backend fd=%d (%s:%d)\n",
                                        cli_fd, cliip, ntohs(cli_addr.sin_port), 
                                        backend_fd, target_ip, target_port);
                }
            }
            else
            {
                if (fd < 0 || fd >= max_fd || peer_fds[fd] < 0)
                    continue;

                int target_fd = peer_fds[fd];

                if (ev_flags & (EPOLLERR | EPOLLHUP))
                {
                    printf("socket error: fd=%d, peer=%d\n", fd, target_fd);
                    close_pair(epfd, fd, target_fd);
                    continue;
                }

                char buf[BUF_SIZE] = {0};
                int closed = 0;

                while (1)
                {
                    ssize_t n = read(fd, buf, sizeof(buf));
                    if (n > 0)
                    {
                        ssize_t totlen = 0;
                        while (totlen < n)
                        {
                            ssize_t sent = write(target_fd, buf + totlen, (size_t)(n - totlen));
                            if (sent < 0)
                            {
                                if (errno == EINTR)
                                    continue;
                                if (errno == EAGAIN || errno == EWOULDBLOCK)
                                {
                                    // 송신 버퍼가 일시적으로 꽉 찬 경우
                                    fprintf(stderr, "write error (target_fd:%d, from fd:%d)\n", target_fd, fd);
                                    closed = 1;
                                    break;
                                }

                                perror("write");
                                closed = 1;
                                break;
                            }
                            totlen += sent;
                        }
                        
                        if (closed)
                            break;

                        printf("relay : %.*s(%zd)\n", (int)totlen, buf, totlen);
                    }
                    else if (n == 0)
                    {
                        printf("connection closed: fd=%d (peer=%d)\n", fd, target_fd);
                        closed = 1;
                        break;
                    }
                    else
                    {
                        if (errno == EAGAIN || errno == EWOULDBLOCK)
                            break;
                        if (errno == EINTR)
                            continue;

                        perror("read");
                        closed = 1;
                        break;
                    }
                }

                if (closed)
                {
                    close_pair(epfd, fd, target_fd);
                }
            }
        }
    }

    close_all_peers(epfd);
    free(peer_fds);
    peer_fds = NULL;
    max_fd = 0;

    return 0;
}
