#include <mpi.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>
#include <sys/wait.h>
void mark(const char* path) {
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd >= 0) {
        dprintf(fd, "%d\n", getpid());
        close(fd);
    }
}
int main(int argc, char** argv) {
    int interval = argc > 1 ? std::atoi(argv[1]) : 1;
    if (interval != 0 && interval != 1 && interval != 20) return 2;
    const char* pre = getenv("PMIX_RANK");
    if (pre) {
        char path[32];
        snprintf(path, sizeof path, "entered.%s", pre);
        mark(path);
    }
    MPI_Init(&argc, &argv);
    const char* limit_env = std::getenv("SC_MPI_SECS");
    int limit = limit_env ? std::atoi(limit_env) : 60;
    int rank, size, sum;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &size);
    char path[32];
    std::snprintf(path, sizeof path, "rank.%d.log", rank);
    FILE* out = std::fopen(path, "w");
    if (!out) MPI_Abort(MPI_COMM_WORLD, 2);
    int fd = fcntl(71, F_GETFD);
    auto note = [&](const char* stage, int elapsed) {
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        std::fprintf(out, "%lld.%09ld pid=%d fd71=%d pgid=%d sid=%d marker=%d %s=%d\n",
                     (long long)now.tv_sec, now.tv_nsec, getpid(), fd, getpgrp(), getsid(0),
                     getenv("LSCHED_RESERVATION") != nullptr, stage, elapsed);
        std::fflush(out);
    };
    for (int elapsed = 0; ; elapsed += interval) {
        note("before_allreduce", elapsed);
        if (MPI_Allreduce(&rank, &sum, 1, MPI_INT, MPI_SUM, MPI_COMM_WORLD) != MPI_SUCCESS ||
            sum != size * (size - 1) / 2) MPI_Abort(MPI_COMM_WORLD, 3);
        note("after_allreduce", elapsed);
        if (!elapsed && !rank && getenv("SC_HELPER")) {
            while (access("allow-helper", F_OK) != 0) usleep(10000);
            pid_t child = fork();
            if (child == 0) {
                if (setsid() < 0) _exit(125);
                pid_t detached = fork();
                if (detached != 0) _exit(detached < 0 ? 125 : 0);
                int devnull = open("/dev/null", O_RDWR);
                if (devnull < 0) _exit(125);
                for (int i=0; i<3; ++i) if (dup2(devnull, i) < 0) _exit(125);
                if (devnull > 2) close(devnull);
                mark("helper");
                execl("/bin/sleep", "sleep", "5", (char*)nullptr);
                _exit(126);
            }
            if (child < 0) MPI_Abort(MPI_COMM_WORLD, 4);
            waitpid(child, nullptr, 0);
        }
        if (interval == 0 || elapsed >= limit) break;
        for (unsigned n = interval; n != 0; n = sleep(n)) {}
    }
    note("before_finalize", 60);
    int status = MPI_Finalize();
    note("after_finalize", status);
    return status != MPI_SUCCESS;
}
