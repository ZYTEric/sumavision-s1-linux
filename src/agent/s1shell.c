/*
 * s1shell - 指定地址的裸 TCP shell 监听器
 *
 *   s1shell <bind-addr> <port>
 *
 * 每来一条连接 fork 一个 /bin/sh，socket 直接作为 stdin/stdout/stderr。
 * 存在的理由：busybox 1.21.1 的 nc 没有 -s，无法把监听绑到 127.0.0.1 或 wlan0。
 * 失败时向 stderr 打原因并 exit(1)，便于 init 记录。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

int main(int argc, char **argv)
{
    int srv, one = 1, port;
    struct sockaddr_in sa;

    if (argc < 3) {
        fprintf(stderr, "usage: s1shell <bind-addr> <port>\n");
        return 2;
    }
    port = atoi(argv[2]);

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    if (inet_aton(argv[1], &sa.sin_addr) == 0) {
        fprintf(stderr, "s1shell: bad bind addr %s\n", argv[1]);
        return 2;
    }

    srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("s1shell: socket"); return 1; }
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        perror("s1shell: bind");
        return 1;
    }
    if (listen(srv, 8) < 0) { perror("s1shell: listen"); return 1; }

    signal(SIGCHLD, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    for (;;) {
        int c = accept(srv, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR) continue;
            perror("s1shell: accept");
            break;
        }
        if (fork() == 0) {
            close(srv);
            dup2(c, 0);
            dup2(c, 1);
            dup2(c, 2);
            if (c > 2) close(c);
            execl("/bin/sh", "sh", "-i", (char *)NULL);
            _exit(127);
        }
        close(c);
    }
    return 0;
}
