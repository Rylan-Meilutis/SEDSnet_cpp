// Re-exec support for integration tests whose upstream test runs its own
// binary again (`std::process::Command::new(std::env::current_exe())`)
// with extra environment variables, to get a fresh process-wide schema
// registry per role. The C++ child runs the same gtest case through
// --gtest_filter.
#pragma once

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#include <sys/wait.h>
#include <unistd.h>

namespace process_support {

/// `std::env::current_exe()`.
inline std::string current_exe() {
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0) return {};
    path.resize(std::char_traits<char>::length(path.c_str()));
    return path;
#else
    std::vector<char> buf(4096);
    const ssize_t n = readlink("/proc/self/exe", buf.data(), buf.size() - 1);
    if (n <= 0) return {};
    return std::string(buf.data(), static_cast<size_t>(n));
#endif
}

/// The current gtest case as a --gtest_filter value (`--exact <name>`).
inline std::string current_test_filter() {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    return std::string(info->test_suite_name()) + "." + info->name();
}

struct ChildOutput {
    bool success = false;
    int exit_code = -1;
    std::string output;  // stdout and stderr, interleaved
};

/// `Command::new(current_exe()).args([..exact this test..]).envs(env).output()`.
/// `run_disabled` mirrors cargo's `--ignored` for a DISABLED_ test.
inline ChildOutput run_self(const std::string& filter, const std::vector<std::pair<std::string, std::string>>& env,
                            bool run_disabled) {
    ChildOutput result;
    const std::string exe = current_exe();
    int pipefd[2];
    if (exe.empty() || pipe(pipefd) != 0) return result;
    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid < 0) return result;
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        for (const auto& [key, value] : env) setenv(key.c_str(), value.c_str(), 1);
        const std::string filter_arg = "--gtest_filter=" + filter;
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>(exe.c_str()));
        argv.push_back(const_cast<char*>(filter_arg.c_str()));
        if (run_disabled) argv.push_back(const_cast<char*>("--gtest_also_run_disabled_tests"));
        argv.push_back(nullptr);
        execv(exe.c_str(), argv.data());
        _exit(127);
    }
    close(pipefd[1]);
    char buf[4096];
    for (;;) {
        const ssize_t n = read(pipefd[0], buf, sizeof buf);
        if (n <= 0) break;
        result.output.append(buf, static_cast<size_t>(n));
    }
    close(pipefd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
    }
    result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    // gtest exits 0 even when the filter matched nothing; a child must have
    // actually run the case.
    result.success = result.exit_code == 0 && result.output.find("[  PASSED  ] 1 test") != std::string::npos;
    return result;
}

/// `std::env::var_os(name)`.
inline const char* env(const char* name) { return std::getenv(name); }

/// A fresh directory under the temp dir (`std::env::temp_dir().join(..)` + `create_dir`).
inline std::string make_temp_dir(const char* prefix) {
    const char* tmp = std::getenv("TMPDIR");
    std::string pattern = std::string(tmp && *tmp ? tmp : "/tmp") + "/" + prefix + "-XXXXXX";
    std::vector<char> buf(pattern.begin(), pattern.end());
    buf.push_back('\0');
    if (mkdtemp(buf.data()) == nullptr) return {};
    return std::string(buf.data());
}

}  // namespace process_support
