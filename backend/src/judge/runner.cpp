#include "judge/runner.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <sstream>
#include <string>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace minioj::judge {

namespace sc = std::chrono;

namespace {

namespace fs = std::filesystem;

std::atomic<std::uint64_t> g_cgroup_counter{0};

bool writeTextFile(const std::string& path, const std::string& content) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        return false;
    }
    output << content;
    output.flush();
    return static_cast<bool>(output);
}

std::string readTextFile(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return {};
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

// Per-run cgroup v2 scope.
//
// The kernel itself enforces memory.max and OOM-kills the process when it tries to
// charge more than the limit, and memory.peak reports the peak charged to *this*
// cgroup. That replaces two weak points of the old scheme:
//   - RLIMIT_AS at 2x only reported MLE reliably in (limit, 2x limit]; a process that
//     asked for several times the limit had malloc fail and showed up as RE;
//   - RUSAGE_CHILDREN.ru_maxrss is a process-wide high-water mark, so concurrent
//     judged submissions polluted each other's memory numbers.
// If the cgroup cannot be created (not mounted, not writable) the runner falls back
// to the RLIMIT_AS + ru_maxrss behaviour.
class CgroupScope {
public:
    CgroupScope() = default;
    CgroupScope(const CgroupScope&) = delete;
    CgroupScope& operator=(const CgroupScope&) = delete;
    ~CgroupScope() { remove(); }

    bool create(std::uint64_t memory_limit_bytes) {
        const std::string name = "minioj-run-" + std::to_string(::getpid()) + "-" +
                                 std::to_string(g_cgroup_counter.fetch_add(1));
        path_ = "/sys/fs/cgroup/" + name;
        std::error_code ec;
        fs::create_directory(path_, ec);
        if (ec) {
            path_.clear();
            return false;
        }
        if (!writeTextFile(path_ + "/memory.max", std::to_string(memory_limit_bytes))) {
            remove();
            return false;
        }
        // Best effort: no swap for judged processes. Not every kernel exposes the file.
        writeTextFile(path_ + "/memory.swap.max", "0");
        return true;
    }

    bool active() const { return !path_.empty(); }

    bool addProcess(pid_t pid) {
        return active() && writeTextFile(path_ + "/cgroup.procs", std::to_string(pid));
    }

    std::uint64_t peakBytes() const {
        if (!active()) {
            return 0;
        }
        try {
            return std::stoull(readTextFile(path_ + "/memory.peak"));
        } catch (...) {
            return 0;
        }
    }

    bool oomKilled() const {
        if (!active()) {
            return false;
        }
        std::istringstream events(readTextFile(path_ + "/memory.events"));
        std::string key;
        std::uint64_t value = 0;
        while (events >> key >> value) {
            if ((key == "oom_kill" || key == "oom_group_kill") && value > 0) {
                return true;
            }
        }
        return false;
    }

    void remove() {
        if (!path_.empty()) {
            std::error_code ec;
            fs::remove(path_, ec);
            path_.clear();
        }
    }

private:
    std::string path_;
};

// Deny the socket syscalls for judged programs. A submission has no business touching
// the network, and a seccomp filter installed with PR_SET_NO_NEW_PRIVS cannot be
// removed again, including across execve. Blocked calls fail with EPERM.
bool installNetworkSeccompFilter() {
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
#define MINIOJ_DENY_SYSCALL(name)                                              \
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_##name, 0, 1),               \
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA)),
#ifdef __NR_socket
        MINIOJ_DENY_SYSCALL(socket)
#endif
#ifdef __NR_socketpair
        MINIOJ_DENY_SYSCALL(socketpair)
#endif
#ifdef __NR_connect
        MINIOJ_DENY_SYSCALL(connect)
#endif
#ifdef __NR_bind
        MINIOJ_DENY_SYSCALL(bind)
#endif
#ifdef __NR_listen
        MINIOJ_DENY_SYSCALL(listen)
#endif
#ifdef __NR_accept
        MINIOJ_DENY_SYSCALL(accept)
#endif
#ifdef __NR_accept4
        MINIOJ_DENY_SYSCALL(accept4)
#endif
#ifdef __NR_sendto
        MINIOJ_DENY_SYSCALL(sendto)
#endif
#ifdef __NR_recvfrom
        MINIOJ_DENY_SYSCALL(recvfrom)
#endif
#ifdef __NR_sendmsg
        MINIOJ_DENY_SYSCALL(sendmsg)
#endif
#ifdef __NR_recvmsg
        MINIOJ_DENY_SYSCALL(recvmsg)
#endif
#ifdef __NR_sendmmsg
        MINIOJ_DENY_SYSCALL(sendmmsg)
#endif
#ifdef __NR_recvmmsg
        MINIOJ_DENY_SYSCALL(recvmmsg)
#endif
#ifdef __NR_setsockopt
        MINIOJ_DENY_SYSCALL(setsockopt)
#endif
#ifdef __NR_getsockopt
        MINIOJ_DENY_SYSCALL(getsockopt)
#endif
#ifdef __NR_shutdown
        MINIOJ_DENY_SYSCALL(shutdown)
#endif
#undef MINIOJ_DENY_SYSCALL
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };

    struct sock_fprog program{};
    program.len = static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0]));
    program.filter = filter;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        return false;
    }
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
}

// limit_address_space is false when a cgroup enforces the memory ceiling: RLIMIT_AS
// would otherwise turn "asked for more than the limit" back into an early malloc
// failure instead of letting the kernel charge and OOM-kill the process.
bool applyLimits(const RunRequest& request, bool limit_address_space) {
    rlimit limit{};

    limit.rlim_cur = static_cast<rlim_t>((request.time_limit.count() + 999) / 1000 + 1);
    limit.rlim_max = limit.rlim_cur + 1;
    if (setrlimit(RLIMIT_CPU, &limit) != 0) {
        return false;
    }

    if (limit_address_space) {
        limit.rlim_cur = request.memory_limit_bytes * 2;
        limit.rlim_max = request.memory_limit_bytes * 2;
        if (setrlimit(RLIMIT_AS, &limit) != 0) {
            return false;
        }
    }

    limit.rlim_cur = request.output_limit_bytes;
    limit.rlim_max = request.output_limit_bytes;
    if (setrlimit(RLIMIT_FSIZE, &limit) != 0) {
        return false;
    }

    return true;
}

bool writeAll(int fd, std::string_view content) {
    std::size_t total = 0;
    while (total < content.size()) {
        const ssize_t written = write(fd, content.data() + total, content.size() - total);
        if (written < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        total += static_cast<std::size_t>(written);
    }
    return true;
}

void drainPipe(int fd, std::string& sink) {
    char buffer[4096];
    while (true) {
        const ssize_t bytes = read(fd, buffer, sizeof(buffer));
        if (bytes <= 0) {
            break;
        }
        sink.append(buffer, static_cast<std::size_t>(bytes));
    }
}

std::uint32_t memoryInMb(std::int64_t kilobytes) {
    if (kilobytes <= 0) {
        return 0;
    }
    return static_cast<std::uint32_t>((static_cast<std::uint64_t>(kilobytes) + 1023) / 1024);
}

}

RunResult runBinary(const RunRequest& request) {
    if (request.binary_path.empty()) {
        return {RunStatus::SpawnError, 0, 0, {}, "binary path is empty", -1, -1};
    }
    if (access(request.binary_path.c_str(), X_OK) != 0) {
        return {RunStatus::SpawnError, 0, 0, {}, std::string("binary not executable: ") + std::strerror(errno), -1, -1};
    }

    CgroupScope cgroup;
    cgroup.create(request.memory_limit_bytes);

    int stdin_pipe[2];
    int stdout_pipe[2];
    int stderr_pipe[2];
    int sync_pipe[2];
    if (pipe(stdin_pipe) != 0 || pipe(stdout_pipe) != 0 || pipe(stderr_pipe) != 0 || pipe(sync_pipe) != 0) {
        return {RunStatus::SpawnError, 0, 0, {}, std::string("pipe failed: ") + std::strerror(errno), -1, -1};
    }

    const auto start = sc::steady_clock::now();
    const pid_t pid = fork();
    if (pid < 0) {
        close(stdin_pipe[0]); close(stdin_pipe[1]);
        close(stdout_pipe[0]); close(stdout_pipe[1]);
        close(stderr_pipe[0]); close(stderr_pipe[1]);
        close(sync_pipe[0]); close(sync_pipe[1]);
        return {RunStatus::SpawnError, 0, 0, {}, std::string("fork failed: ") + std::strerror(errno), -1, -1};
    }

    if (pid == 0) {
        close(sync_pipe[1]);
        close(stdin_pipe[1]);
        close(stdout_pipe[0]);
        close(stderr_pipe[0]);
        dup2(stdin_pipe[0], STDIN_FILENO);
        dup2(stdout_pipe[1], STDOUT_FILENO);
        dup2(stderr_pipe[1], STDERR_FILENO);
        close(stdin_pipe[0]);
        close(stdout_pipe[1]);
        close(stderr_pipe[1]);

        // Block until the parent has moved us into the memory cgroup (or decided there
        // is none) so that no user code runs outside the ceiling.
        char release = 0;
        while (read(sync_pipe[0], &release, 1) < 0 && errno == EINTR) {
        }
        close(sync_pipe[0]);

        if (!applyLimits(request, !cgroup.active())) {
            _exit(125);
        }
        if (!installNetworkSeccompFilter()) {
            _exit(126);
        }

        if (request.argv.empty()) {
            execl(request.binary_path.c_str(), request.binary_path.c_str(), static_cast<char*>(nullptr));
        } else {
            std::vector<char*> args;
            args.reserve(request.argv.size() + 2);
            args.push_back(const_cast<char*>(request.binary_path.c_str()));
            for (const auto& arg : request.argv) {
                args.push_back(const_cast<char*>(arg.c_str()));
            }
            args.push_back(nullptr);
            execv(request.binary_path.c_str(), args.data());
        }
        _exit(127);
    }

    close(stdin_pipe[0]);
    close(stdout_pipe[1]);
    close(stderr_pipe[1]);
    close(sync_pipe[0]);

    if (cgroup.active() && !cgroup.addProcess(pid)) {
        // Could not place the child: drop the scope so the fallback logic applies.
        cgroup.remove();
    }
    {
        const char release = 1;
        const ssize_t ignored = write(sync_pipe[1], &release, 1);
        (void)ignored;
    }
    close(sync_pipe[1]);

    if (!request.stdin_content.empty()) {
        if (!writeAll(stdin_pipe[1], request.stdin_content)) {
            // ignore failure; child may have already exited
        }
    }
    close(stdin_pipe[1]);

    std::string stdout_sink;
    std::string stderr_sink;
    std::thread stdout_reader([&stdout_sink, fd = stdout_pipe[0]]() { drainPipe(fd, stdout_sink); });
    std::thread stderr_reader([&stderr_sink, fd = stderr_pipe[0]]() { drainPipe(fd, stderr_sink); });

    int status = 0;
    bool killed_by_timeout = false;
    while (true) {
        const pid_t result = waitpid(pid, &status, WNOHANG);
        if (result == pid) {
            break;
        }
        if (result < 0) {
            killed_by_timeout = true;
            break;
        }
        const auto elapsed = sc::steady_clock::now() - start;
        if (elapsed > request.time_limit) {
            killed_by_timeout = true;
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            break;
        }
        std::this_thread::sleep_for(sc::milliseconds(5));
    }

    stdout_reader.join();
    stderr_reader.join();
    close(stdout_pipe[0]);
    close(stderr_pipe[0]);

    rusage usage{};
    getrusage(RUSAGE_CHILDREN, &usage);
    const auto elapsed_ms = static_cast<std::uint32_t>(
        sc::duration_cast<sc::milliseconds>(sc::steady_clock::now() - start).count());

    // With a cgroup, memory.peak is this process's peak charge and memory.events tells
    // us whether the kernel had to OOM-kill it for crossing memory.max. ru_maxrss stays
    // as the fallback (it is a process-wide high-water mark, so it is only an estimate).
    std::uint32_t memory_mb = memoryInMb(usage.ru_maxrss);
    bool cgroup_oom = false;
    if (cgroup.active()) {
        const std::uint64_t peak_bytes = cgroup.peakBytes();
        if (peak_bytes > 0) {
            memory_mb = static_cast<std::uint32_t>((peak_bytes + 1024 * 1024 - 1) / (1024 * 1024));
        }
        cgroup_oom = cgroup.oomKilled();
    }

    RunResult result;
    result.time_ms = elapsed_ms;
    result.memory_mb = memory_mb;
    result.stdout_output = std::move(stdout_sink);
    result.stderr_output = std::move(stderr_sink);

    if (killed_by_timeout) {
        result.status = RunStatus::Timeout;
        return result;
    }

    const bool rssExceeded =
        cgroup_oom ||
        static_cast<std::uint64_t>(result.memory_mb) * 1024 * 1024 > request.memory_limit_bytes;

    if (WIFEXITED(status)) {
        result.exit_code = WEXITSTATUS(status);
        if (rssExceeded) {
            result.status = RunStatus::MemoryLimit;
            return result;
        }
        if (result.exit_code == 0) {
            result.status = RunStatus::Ok;
        } else {
            result.status = RunStatus::RuntimeError;
        }
        return result;
    }

    if (WIFSIGNALED(status)) {
        result.signal = WTERMSIG(status);
        if (rssExceeded) {
            result.status = RunStatus::MemoryLimit;
            result.signal = 0;
            return result;
        }
        result.status = RunStatus::RuntimeError;
        return result;
    }

    result.status = RunStatus::RuntimeError;
    return result;
}

}