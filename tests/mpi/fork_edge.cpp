#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

pid_t edge_fork() {
    static int ordinal = 0;
    const char* edge = getenv("SC_FORK_EDGE");
    if (edge && ++ordinal <= atoi(edge)) {
        int fd = open(ordinal == 1 ? "before-fork-1" : "before-fork-2",
                      O_WRONLY | O_CREAT | O_TRUNC, 0600);
        dprintf(fd, "%d\n", getpid());
        close(fd);
        raise(SIGSTOP);
    }
    return fork();
}
__attribute__((used, section("__DATA,__interpose")))
static const struct { decltype(&fork) interposed, original; } binding{edge_fork, fork};
