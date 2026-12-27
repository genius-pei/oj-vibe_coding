#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace minioj::judge {

enum class RunStatus {
    Ok,
    Timeout,
    MemoryLimit,
    RuntimeError,
    SpawnError
};

struct RunRequest {
    std::string binary_path;
    // Arguments passed after argv[0]. Empty for compiled binaries; used to run an
    // interpreter (e.g. binary_path = /usr/bin/python3, argv = {main.py}).
    std::vector<std::string> argv;
    std::string stdin_content;
    std::chrono::milliseconds time_limit{500};
    std::uint64_t memory_limit_bytes{256ull * 1024 * 1024};
    std::uint64_t output_limit_bytes{16ull * 1024 * 1024};
};

struct RunResult {
    RunStatus status{RunStatus::Ok};
    std::uint32_t time_ms{0};
    std::uint32_t memory_mb{0};
    std::string stdout_output;
    std::string stderr_output;
    int exit_code{-1};
    int signal{-1};
};

RunResult runBinary(const RunRequest& request);

}