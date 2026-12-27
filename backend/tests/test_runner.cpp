#include "judge/compiler.hpp"
#include "judge/runner.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace minioj {
namespace {

using judge::CompileRequest;
using judge::CompileResult;
using judge::compileSource;
using judge::RunRequest;
using judge::RunResult;
using judge::RunStatus;
using judge::runBinary;

namespace fs = std::filesystem;

class RunnerTest : public ::testing::Test {
protected:
    void SetUp() override {
        char template_path[] = "/tmp/minioj_runner_XXXXXX";
        const int fd = mkstemp(template_path);
        ASSERT_GE(fd, 0);
        ::close(fd);
        ::unlink(template_path);
        work_dir_ = template_path;
        fs::create_directories(work_dir_);
    }

    void TearDown() override {
        std::error_code ec;
        fs::remove_all(work_dir_, ec);
    }

    bool compileInto(const std::string& name, const std::string& source) {
        CompileRequest request;
        request.source_filename = name + ".cpp";
        request.binary_filename = name;
        request.source_code = source;
        request.working_directory = work_dir_;
        const CompileResult result = compileSource(request);
        if (!result.ok) {
            ADD_FAILURE() << "compile failed: " << result.stderr_output;
            return false;
        }
        return true;
    }

    fs::path work_dir_;
};

TEST_F(RunnerTest, EchoesStdinToStdout) {
    ASSERT_TRUE(compileInto("echo",
        "#include <cstdio>\n"
        "int main(){int x; std::scanf(\"%d\",&x); std::printf(\"%d\\n\", x*2); return 0;}\n"));

    RunRequest request;
    request.binary_path = (work_dir_ / "echo").string();
    request.stdin_content = "21\n";
    request.time_limit = std::chrono::milliseconds(2000);

    const auto result = runBinary(request);
    EXPECT_EQ(result.status, RunStatus::Ok);
    EXPECT_EQ(result.stdout_output, "42\n");
    EXPECT_EQ(result.exit_code, 0);
    EXPECT_GT(result.memory_mb, 0u);
}

TEST_F(RunnerTest, CapturesExitCodeAsRuntimeError) {
    ASSERT_TRUE(compileInto("fail",
        "int main(){return 7;}\n"));

    RunRequest request;
    request.binary_path = (work_dir_ / "fail").string();
    request.time_limit = std::chrono::milliseconds(2000);

    const auto result = runBinary(request);
    EXPECT_EQ(result.status, RunStatus::RuntimeError);
    EXPECT_EQ(result.exit_code, 7);
}

TEST_F(RunnerTest, TimesOutInfiniteLoop) {
    ASSERT_TRUE(compileInto("loop",
        "#include <thread>\n"
        "#include <chrono>\n"
        "int main(){ while(true){ std::this_thread::sleep_for(std::chrono::milliseconds(50)); } return 0;}\n"));

    RunRequest request;
    request.binary_path = (work_dir_ / "loop").string();
    request.time_limit = std::chrono::milliseconds(300);
    request.memory_limit_bytes = 256ull * 1024 * 1024;

    const auto result = runBinary(request);
    EXPECT_EQ(result.status, RunStatus::Timeout);
}

TEST_F(RunnerTest, TriggersMemoryLimit) {
    // The sandbox sets RLIMIT_AS to twice the memory limit and classifies by peak RSS.
    // A single huge malloc therefore fails early (the program exits 99 with low RSS and
    // is reported as a runtime error), so the program has to grow RSS in chunks: it
    // touches each 1 MB block until the address-space limit stops the allocation.
    ASSERT_TRUE(compileInto("mem",
        "#include <cstdint>\n"
        "#include <cstdlib>\n"
        "int main(){\n"
        "  const std::size_t chunk = 1ull << 20;\n"
        "  for (int i = 0; i < 256; ++i) {\n"
        "    auto* p = (volatile char*)std::malloc(chunk);\n"
        "    if (!p) return 0;\n"
        "    for (std::size_t j = 0; j < chunk; j += 4096) p[j] = (char)j;\n"
        "  }\n"
        "  return 0;\n"
        "}\n"));

    RunRequest request;
    request.binary_path = (work_dir_ / "mem").string();
    request.time_limit = std::chrono::milliseconds(5000);
    request.memory_limit_bytes = 32ull * 1024 * 1024;

    const auto result = runBinary(request);
    if (result.status != RunStatus::MemoryLimit) {
        ADD_FAILURE() << "expected MemoryLimit, got status=" << static_cast<int>(result.status)
                      << " signal=" << result.signal
                      << " exit=" << result.exit_code
                      << " mem_mb=" << result.memory_mb;
    }
    EXPECT_EQ(result.status, RunStatus::MemoryLimit);
}

TEST_F(RunnerTest, CapturesSegfaultAsRuntimeError) {
    ASSERT_TRUE(compileInto("crash",
        "#include <cstddef>\n"
        "int main(){ volatile std::nullptr_t p = nullptr; return *(int*)p; }\n"));

    RunRequest request;
    request.binary_path = (work_dir_ / "crash").string();
    request.time_limit = std::chrono::milliseconds(2000);

    const auto result = runBinary(request);
    EXPECT_EQ(result.status, RunStatus::RuntimeError);
    EXPECT_NE(result.signal, 0);
}

TEST_F(RunnerTest, ReportsSpawnErrorForMissingBinary) {
    RunRequest request;
    request.binary_path = (work_dir_ / "does_not_exist").string();
    request.time_limit = std::chrono::milliseconds(1000);
    const auto result = runBinary(request);
    EXPECT_EQ(result.status, RunStatus::SpawnError);
}

TEST_F(RunnerTest, ReportsSpawnErrorForEmptyPath) {
    RunRequest request;
    request.binary_path = "";
    const auto result = runBinary(request);
    EXPECT_EQ(result.status, RunStatus::SpawnError);
}

// Requires a writable cgroup v2 hierarchy (the runner uses memory.max there). On hosts
// without one the runner falls back to RLIMIT_AS and this scenario is not decidable.
static bool canCreateCgroup() {
    const std::string probe = "/sys/fs/cgroup/minioj-probe-" + std::to_string(::getpid());
    std::error_code ec;
    fs::create_directory(probe, ec);
    if (ec) {
        return false;
    }
    fs::remove(probe, ec);
    return true;
}

TEST_F(RunnerTest, SingleHugeAllocationIsMemoryLimitUnderCgroup) {
    if (!canCreateCgroup()) {
        GTEST_SKIP() << "cgroup v2 not writable; RLIMIT_AS fallback in use";
    }
    // One allocation several times the limit, then touch every page. Under RLIMIT_AS the
    // malloc itself failed and the program exited 99 (reported as RE); under the cgroup
    // the pages are charged, the kernel OOM-kills the process and the verdict is MLE.
    ASSERT_TRUE(compileInto("bighog",
        "#include <cstddef>\n"
        "#include <cstdlib>\n"
        "int main(){\n"
        "  const std::size_t n = 256ull << 20;\n"
        "  volatile char* p = (volatile char*)std::malloc(n);\n"
        "  if (!p) return 99;\n"
        "  for (std::size_t i = 0; i < n; i += 4096) p[i] = (char)i;\n"
        "  return 0;\n"
        "}\n"));

    RunRequest request;
    request.binary_path = (work_dir_ / "bighog").string();
    request.time_limit = std::chrono::milliseconds(5000);
    request.memory_limit_bytes = 32ull * 1024 * 1024;

    const auto result = runBinary(request);
    EXPECT_EQ(result.status, RunStatus::MemoryLimit)
        << "exit=" << result.exit_code << " signal=" << result.signal
        << " mem_mb=" << result.memory_mb;
}

TEST_F(RunnerTest, DeniesSocketSyscalls) {
    ASSERT_TRUE(compileInto("netsock",
        "#include <cerrno>\n"
        "#include <cstdio>\n"
        "#include <sys/socket.h>\n"
        "int main(){ int fd = ::socket(AF_INET, SOCK_STREAM, 0); std::printf(\"%d %d\\n\", fd, errno); return 0; }\n"));

    RunRequest request;
    request.binary_path = (work_dir_ / "netsock").string();
    request.time_limit = std::chrono::milliseconds(2000);

    const auto result = runBinary(request);
    if (result.exit_code == 126) {
        GTEST_SKIP() << "seccomp filter could not be installed in this environment";
    }
    EXPECT_EQ(result.status, RunStatus::Ok) << "exit=" << result.exit_code;
    // fd == -1, errno == EPERM (1), set by the seccomp filter
    EXPECT_EQ(result.stdout_output, "-1 1\n");
}

}
}