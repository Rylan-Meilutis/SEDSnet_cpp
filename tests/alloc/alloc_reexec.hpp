// Re-running this test executable as a child process, for the upstream
// allocation tests that isolate a case in a fresh process
// (`std::process::Command::new(std::env::current_exe())`).
#pragma once

#include <gtest/gtest.h>

#include <cstdio>
#include <string>
#include <sys/wait.h>

namespace sedsnet_alloc_test {

struct ChildRun {
    bool success = false;
    std::string output;
};

/// Runs only `test_name` (`Suite.Test`) of this executable in a child
/// process with `env_name=env_value` set, capturing stdout and stderr.
inline ChildRun run_self(const std::string& test_name, const std::string& env_name, const std::string& env_value) {
    auto quote = [](const std::string& s) {
        std::string out = "'";
        for (char c : s) {
            if (c == '\'') out += "'\\''";
            else out += c;
        }
        return out + "'";
    };
    const std::string exe = testing::internal::GetArgvs().at(0);
    const std::string cmd = env_name + "=" + quote(env_value) + " " + quote(exe) +
                            " --gtest_filter=" + quote(test_name) + " 2>&1";
    ChildRun run;
    FILE* pipe = popen(cmd.c_str(), "r");
    if (pipe == nullptr) return run;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, pipe)) > 0) run.output.append(buf, n);
    int status = pclose(pipe);
    run.success = status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    return run;
}

}  // namespace sedsnet_alloc_test
