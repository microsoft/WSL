/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    LoginSessionTests.cpp

Abstract:

    Regression tests for the login-session timeout decision logic of
    CreateLoginSession() (src/linux/init/config.cpp).

    The tests run the real decision logic (same body as config.cpp) against a
    virtual-clock model of the measured cold-boot timelines, with forkpty()
    modeled per POSIX: *amaster receives the pty master fd and the return value
    is the child pid (fd != pid, so a waitpid() call that passes the fd instead
    of the pid is observable). Two shapes are exercised:

      - CreateLoginSession_Current: the current body (grace window + waitpid on
        the forkpty child pid + SIGCHLD default disposition before forkpty).
      - CreateLoginSession_Legacy: the original fixed-budget body, kept as the
        behavioral baseline for the false-negative cases.

    In addition, structural assertions are made against src/linux/init/config.cpp
    itself so the fd/pid regression (waitpid on the pty master fd) and the
    SIGCHLD-after-forkpty race cannot silently return:

      - the grace constant and the combined deadline exist,
      - waitpid() is called with LoginPid (the forkpty return value), never with
        LoginLeader (the pty master fd),
      - signal(SIGCHLD, SIG_DFL) precedes forkpty() inside CreateLoginSession.

    Build & run (Linux):

        g++ -std=c++20 -O2 -Wall -Wextra \
            test/linux/init/LoginSessionTests.cpp -o login_session_tests
        ./login_session_tests src/linux/init/config.cpp

--*/

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <format>
#include <csignal>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>

static double g_now_s = 0.0; // virtual seconds since boot

#define LOG_INFO(...)    g_log.push_back(std::format("INFO  " __VA_ARGS__))
#define LOG_WARNING(...) g_log.push_back(std::format("WARN  " __VA_ARGS__))
#define LOG_ERROR(...)   g_log.push_back(std::format("ERROR " __VA_ARGS__))
#define THROW_ERRNO(e)   throw std::runtime_error(std::format("errno {}", e))

static std::vector<std::string> g_log;

namespace wil {
struct scope_exit_t
{
    std::function<void()> f;
    explicit scope_exit_t(std::function<void()> fn) : f(std::move(fn)) {}
    void reset() { f = nullptr; }
    ~scope_exit_t() { if (f) f(); }
};
inline scope_exit_t scope_exit(std::function<void()> fn) { return scope_exit_t(std::move(fn)); }
} // namespace wil

namespace wsl::shared::retry {
constexpr auto AlwaysRetry = []() { return true; };
// Virtual-clock mirror of src/shared/inc/retryshared.h (same loop/deadline semantics,
// sleep replaced by a virtual advance equal to the period).
template <typename T, typename TPeriod, typename TTimeout>
T RetryWithTimeout(
    const std::function<T()>& routine,
    TPeriod retryPeriod,
    TTimeout timeout,
    const std::function<bool()>& retryPred = AlwaysRetry)
{
    double stop = g_now_s + std::chrono::duration_cast<std::chrono::duration<double>>(timeout).count();
    double period = std::chrono::duration_cast<std::chrono::duration<double>>(retryPeriod).count();
    for (;;)
    {
        try
        {
            return routine();
        }
        catch (...)
        {
            if (!retryPred() || g_now_s > stop)
            {
                throw;
            }
            g_now_s += period;
        }
    }
}
} // namespace wsl::shared::retry

// ---------------- boot model ----------------
struct BootModel
{
    double t_request_s = 0.0;     // when /init sent CreateLoginSession
    double t_active_s = -1.0;     // user@UID 'Started' (measured); <0 => never active
    double t_child_exit_s = -1.0; // login child exits; <0 => stays alive (success shape)
    int child_status = 0;         // exit code (if child_signal == 0)
    int child_signal = 0;         // !=0 => child is killed by this signal
    bool unit_failed = false;     // systemctl is-active returns "failed\n"
    bool sigdfl_before_fork = false; // current shape: SIG_DFL set before forkpty
};
static BootModel g_model;
static constexpr double ExecCost = 0.25;

// child lifecycle via pipe: parent writes when virtual clock passes exit time; child exits.
static int g_pipe_read = -1, g_pipe_write = -1;
static pid_t g_child_pid = 0;
static int g_master_fd = -1; // models the pty master fd (intentionally != the child pid)

static void EnsureChild()
{
    if (g_child_pid)
    {
        return;
    }
    int fds[2];
    if (pipe(fds) != 0)
    {
        perror("pipe");
        exit(1);
    }
    g_pipe_read = fds[0];
    g_pipe_write = fds[1];
    pid_t pid = fork();
    if (pid == 0)
    {
        close(g_pipe_write);
        char b = 0;
        ssize_t r = read(g_pipe_read, &b, 1); // blocks until parent signals exit (or EOF on cleanup)
        (void)r;
        _exit(r == 1 ? static_cast<unsigned char>(b) : 0);
    }
    g_child_pid = pid;
    close(g_pipe_read);
    g_pipe_read = -1;
    if (g_master_fd < 0)
    {
        g_master_fd = open("/dev/null", O_RDONLY);
        if (g_master_fd < 0)
        {
            perror("open /dev/null");
            exit(1);
        }
    }
}

// POSIX forkpty() semantics: parent receives the child pid as return value and the pty
// master fd through *amaster. With the legacy shape (SIGCHLD ignored at fork time), a
// child exiting before the parent sets SIG_DFL is auto-reaped -> waitpid() returns
// -1/ECHILD; the current shape preserves the status until waitpid() collects it.
static int HarnessForkpty(int* amaster, bool sigchld_ignored)
{
    EnsureChild();
    if (sigchld_ignored && g_model.t_child_exit_s >= 0 && g_model.t_child_exit_s <= g_now_s)
    {
        char b = static_cast<char>(g_model.child_status);
        [[maybe_unused]] auto n = write(g_pipe_write, &b, 1);
        close(g_pipe_write);
        g_pipe_write = -1;
        usleep(2000);
        int st = 0;
        waitpid(g_child_pid, &st, 0); // SIG_IGN disposition reaps it automatically
    }
    *amaster = g_master_fd;
    return static_cast<int>(g_child_pid);
}

static void MaybeKillChild()
{
    if (g_model.t_child_exit_s < 0 || !g_child_pid || g_pipe_write < 0 || g_now_s < g_model.t_child_exit_s)
    {
        return;
    }
    if (g_model.child_signal != 0)
    {
        kill(g_child_pid, g_model.child_signal);
    }
    else
    {
        char b = static_cast<char>(g_model.child_status);
        [[maybe_unused]] auto n = write(g_pipe_write, &b, 1);
    }
    close(g_pipe_write);
    g_pipe_write = -1;
    usleep(2000); // let the real child wake/exit so waitpid(WNOHANG) sees a zombie
}

static int UtilExecCommandLine_stub(const char* cmd, std::string* output)
{
    g_now_s += ExecCost;
    MaybeKillChild();
    std::string s = cmd;
    if (s.find("is-active") != std::string::npos)
    {
        if (g_model.unit_failed)
        {
            *output = "failed\n";
            return 1;
        }
        if (g_model.t_active_s >= 0 && g_now_s >= g_model.t_active_s)
        {
            *output = "active\n";
            return 0;
        }
        *output = "inactive\n";
        return 3;
    }
    return 1;
}

// ---------------- the variants (bodies mirror config.cpp) ----------------
static int BootInitTimeout = 10 * 1000; // WslDistributionConfig.h:74 default

static std::map<unsigned, int> LoginSessions; // memoization map (reset per case)

// Original fixed-budget shape (baseline).
static bool CreateLoginSession_Legacy(unsigned Uid)
{
    static std::mutex LoginSessionsLock;
    LoginSessionsLock.lock();
    auto Unlock = wil::scope_exit([&]() { LoginSessionsLock.unlock(); });
    if (LoginSessions.contains(Uid))
    {
        return true;
    }

    int LoginLeader;
    const int Result = HarnessForkpty(&LoginLeader, false);
    if (Result < 0)
    {
        LOG_ERROR("forkpty failed {}", errno);
        return false;
    }

    LoginSessions.emplace(Uid, LoginLeader);

    if (BootInitTimeout > 0)
    {
        auto cmd = std::format("systemctl is-active user@{}.service", Uid);
        try
        {
            return wsl::shared::retry::RetryWithTimeout<bool>(
                [&]() {
                    std::string Output;
                    auto exitCode = UtilExecCommandLine_stub(cmd.c_str(), &Output);
                    if (exitCode == 0)
                    {
                        return true;
                    }
                    else if (Output == "failed\n")
                    {
                        LOG_ERROR("{} returned: {}", cmd, Output);
                        return false;
                    }
                    THROW_ERRNO(EAGAIN);
                },
                std::chrono::milliseconds{250},
                std::chrono::milliseconds{BootInitTimeout});
        }
        catch (...)
        {
            LOG_ERROR("Timed out waiting for user session for uid={}", Uid);
            return false;
        }
    }
    return true;
}

// Current shape: mirrors config.cpp CreateLoginSession() - SIG_DFL before forkpty,
// grace window, waitpid on the child pid, fail-fast on unit failure / login exit.
static bool CreateLoginSession_Current(unsigned Uid)
{
    static std::mutex LoginSessionsLock;
    LoginSessionsLock.lock();
    auto Unlock = wil::scope_exit([&]() { LoginSessionsLock.unlock(); });
    if (LoginSessions.contains(Uid))
    {
        return true;
    }

    signal(SIGCHLD, SIG_DFL);
    auto restoreDisposition = wil::scope_exit([]() { signal(SIGCHLD, SIG_IGN); });

    int LoginLeader;
    const int Result = HarnessForkpty(&LoginLeader, false);
    if (Result < 0)
    {
        LOG_ERROR("forkpty failed {}", errno);
        return false;
    }
    else if (Result == 0)
    {
        Unlock.reset();
        _exit(execl("/bin/login", "/bin/login", "-f", "user", nullptr));
    }

    LoginSessions.emplace(Uid, LoginLeader);
    const pid_t LoginPid = Result;

    if (BootInitTimeout > 0)
    {
        auto cmd = std::format("systemctl is-active user@{}.service", Uid);
        constexpr std::chrono::milliseconds LoginSessionGraceTimeout{60 * 1000};
        try
        {
            return wsl::shared::retry::RetryWithTimeout<bool>(
                [&]() {
                    std::string Output;
                    auto exitCode = UtilExecCommandLine_stub(cmd.c_str(), &Output);
                    if (exitCode == 0)
                    {
                        return true;
                    }
                    else if (Output == "failed\n")
                    {
                        LOG_ERROR("{} returned: {}", cmd, Output);
                        return false;
                    }
                    int Status = 0;
                    if (waitpid(LoginPid, &Status, WNOHANG) == LoginPid)
                    {
                        if ((WIFEXITED(Status) && WEXITSTATUS(Status) != 0) || WIFSIGNALED(Status))
                        {
                            LOG_ERROR(
                                "login for uid={} {}",
                                Uid,
                                WIFSIGNALED(Status) ? std::format("was signaled with {}", WTERMSIG(Status))
                                                    : std::format("exited with status {}", WEXITSTATUS(Status)));
                            return false;
                        }
                    }
                    THROW_ERRNO(EAGAIN);
                },
                std::chrono::milliseconds{250},
                std::chrono::milliseconds{BootInitTimeout + LoginSessionGraceTimeout.count()});
        }
        catch (...)
        {
            LOG_ERROR("Timed out waiting for user session for uid={}", Uid);
            return false;
        }
    }
    return true;
}

// Historical bug shape #1: waitpid() called with the pty master fd (LoginLeader)
// instead of the child pid -> ECHILD -> fail-fast dead. Kept so the harness proves
// it detects that regression.
static bool CreateLoginSession_WaitpidOnFd(unsigned Uid)
{
    static std::mutex LoginSessionsLock;
    LoginSessionsLock.lock();
    auto Unlock = wil::scope_exit([&]() { LoginSessionsLock.unlock(); });
    if (LoginSessions.contains(Uid))
    {
        return true;
    }

    signal(SIGCHLD, SIG_DFL);
    auto restoreDisposition = wil::scope_exit([]() { signal(SIGCHLD, SIG_IGN); });

    int LoginLeader;
    const int Result = HarnessForkpty(&LoginLeader, false);
    if (Result < 0)
    {
        LOG_ERROR("forkpty failed {}", errno);
        return false;
    }
    else if (Result == 0)
    {
        Unlock.reset();
        _exit(execl("/bin/login", "/bin/login", "-f", "user", nullptr));
    }

    LoginSessions.emplace(Uid, LoginLeader);

    if (BootInitTimeout > 0)
    {
        auto cmd = std::format("systemctl is-active user@{}.service", Uid);
        constexpr std::chrono::milliseconds LoginSessionGraceTimeout{60 * 1000};
        try
        {
            return wsl::shared::retry::RetryWithTimeout<bool>(
                [&]() {
                    std::string Output;
                    auto exitCode = UtilExecCommandLine_stub(cmd.c_str(), &Output);
                    if (exitCode == 0)
                    {
                        return true;
                    }
                    else if (Output == "failed\n")
                    {
                        LOG_ERROR("{} returned: {}", cmd, Output);
                        return false;
                    }
                    int Status = 0;
                    if (waitpid(LoginLeader, &Status, WNOHANG) == LoginLeader) // BUG: fd, not pid
                    {
                        if ((WIFEXITED(Status) && WEXITSTATUS(Status) != 0) || WIFSIGNALED(Status))
                        {
                            return false;
                        }
                    }
                    THROW_ERRNO(EAGAIN);
                },
                std::chrono::milliseconds{250},
                std::chrono::milliseconds{BootInitTimeout + LoginSessionGraceTimeout.count()});
        }
        catch (...)
        {
            LOG_ERROR("Timed out waiting for user session for uid={}", Uid);
            return false;
        }
    }
    return true;
}

// Historical bug shape #2: SIG_DFL after forkpty (child can be auto-reaped before the
// parent preserves its status).
static bool CreateLoginSession_SigDflAfterFork(unsigned Uid)
{
    static std::mutex LoginSessionsLock;
    LoginSessionsLock.lock();
    auto Unlock = wil::scope_exit([&]() { LoginSessionsLock.unlock(); });
    if (LoginSessions.contains(Uid))
    {
        return true;
    }

    int LoginLeader;
    const int Result = HarnessForkpty(&LoginLeader, true); // SIGCHLD still ignored at fork
    if (Result < 0)
    {
        LOG_ERROR("forkpty failed {}", errno);
        return false;
    }
    else if (Result == 0)
    {
        Unlock.reset();
        _exit(execl("/bin/login", "/bin/login", "-f", "user", nullptr));
    }

    LoginSessions.emplace(Uid, LoginLeader);
    const pid_t LoginPid = Result;

    signal(SIGCHLD, SIG_DFL); // BUG: too late; an early exit was already auto-reaped
    auto restoreDisposition = wil::scope_exit([]() { signal(SIGCHLD, SIG_IGN); });

    if (BootInitTimeout > 0)
    {
        auto cmd = std::format("systemctl is-active user@{}.service", Uid);
        constexpr std::chrono::milliseconds LoginSessionGraceTimeout{60 * 1000};
        try
        {
            return wsl::shared::retry::RetryWithTimeout<bool>(
                [&]() {
                    std::string Output;
                    auto exitCode = UtilExecCommandLine_stub(cmd.c_str(), &Output);
                    if (exitCode == 0)
                    {
                        return true;
                    }
                    else if (Output == "failed\n")
                    {
                        LOG_ERROR("{} returned: {}", cmd, Output);
                        return false;
                    }
                    int Status = 0;
                    if (waitpid(LoginPid, &Status, WNOHANG) == LoginPid)
                    {
                        if ((WIFEXITED(Status) && WEXITSTATUS(Status) != 0) || WIFSIGNALED(Status))
                        {
                            LOG_ERROR("login for uid={} exited with status {}", Uid, WEXITSTATUS(Status));
                            return false;
                        }
                    }
                    THROW_ERRNO(EAGAIN);
                },
                std::chrono::milliseconds{250},
                std::chrono::milliseconds{BootInitTimeout + LoginSessionGraceTimeout.count()});
        }
        catch (...)
        {
            LOG_ERROR("Timed out waiting for user session for uid={}", Uid);
            return false;
        }
    }
    return true;
}

// ---------------- decision-logic case driver ----------------
struct Case
{
    const char* name;
    double req;
    double act;
    double child_exit;
    int child_status;
    int child_signal;
    bool unit_failed;
    bool expect_warn_legacy;
    double expect_waited_current_max; // max seconds for the current shape (<0 => don't check)
    bool expect_warn_current;
};

static int g_fail = 0;

static void run(Case c, bool (*fn)(unsigned), const char* label, bool expect_warn, double max_waited)
{
    g_model = BootModel{c.req, c.act, c.child_exit, c.child_status, c.child_signal,
                        c.unit_failed, true};
    g_now_s = c.req;
    g_log.clear();
    LoginSessions.clear();
    g_child_pid = 0;
    g_pipe_read = g_pipe_write = -1;

    bool ret = fn(1000);
    double waited = g_now_s - c.req;
    if (g_child_pid)
    {
        if (g_pipe_write >= 0)
        {
            close(g_pipe_write);
        }
        int st = 0;
        waitpid(g_child_pid, &st, 0);
        g_child_pid = 0;
    }
    bool warned = !ret;
    bool ok = (warned == expect_warn) && (max_waited < 0 || waited <= max_waited);
    if (!ok)
    {
        g_fail++;
    }
    printf("%-22s %-10s result=%-5s warn=%-3s waited=%5.1fs expect_warn=%-3s %s   %s\n",
           c.name,
           label,
           ret ? "ok" : "FAIL",
           warned ? "Y" : "n",
           waited,
           expect_warn ? "Y" : "n",
           ok ? "PASS" : "FAIL",
           g_log.empty() ? "" : g_log.back().c_str());
}

// Measured anchors (seconds since boot) from 20-round cold-start trials; child stays
// alive on these boots (the /bin/login session leader survives the session).
static Case g_bootCases[] = {
    {"iter01",        6.41,  6.50, -1, 0, 0, false, false, -1,   false},
    {"iter12",        7.09, 12.82, -1, 0, 0, false, false, 10.5, false},
    {"iter14",        0.02, 31.46, -1, 0, 0, false, true,  32.0, false},
    {"iter15",        0.02, 33.55, -1, 0, 0, false, true,  34.0, false},
    {"iter17",        4.32, 16.10, -1, 0, 0, false, true,  16.5, false},
    {"iter20",        5.82, 28.24, -1, 0, 0, false, true,  28.5, false},
};

static Case g_edgeCases[] = {
    {"login_exit_1",   7.0, -1.0, 10.0, 1, 0,          false, true, 12.0, true},
    {"login_signaled", 7.0, -1.0, 10.0, 0, SIGKILL,    false, true, 12.0, true},
    {"login_exit_0",   7.0, -1.0, 10.0, 0, 0,          false, true, 75.0, true},
    {"login_exit_0_active", 7.0, 20.0, 10.0, 0, 0,     false, true, -1,   false},
    {"unit_failed",    7.0, -1.0, -1.0, 0, 0,          true,  true, 10.0, true},
    {"stuck",          7.0, -1.0, -1.0, 0, 0,          false, true, 75.0, true},
    {"late_beyond_grace", 7.0, 80.0, -1.0, 0, 0,       false, true, 75.0, true},
};

// ---------------- structural assertions on config.cpp ----------------
static std::string read_file(const std::string& path)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f)
    {
        return "";
    }
    std::string out;
    char buf[65536];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    {
        out.append(buf, n);
    }
    fclose(f);
    return out;
}

static bool str_contains(const std::string& text, std::string_view needle)
{
    return text.find(needle) != std::string::npos;
}

static void expect(bool cond, const char* what)
{
    if (!cond)
    {
        g_fail++;
    }
    printf("%-70s %s\n", what, cond ? "PASS" : "FAIL");
}

static void run_structural_tests(const std::string& path)
{
    std::string text = read_file(path);
    if (text.empty())
    {
        g_fail++;
        printf("could not read %s\n", path.c_str());
        return;
    }

    // Locate the definition (not the forward declaration): the definition is followed
    // by the try/catch body and contains "LoginSessionsLock.lock()".
    size_t begin = std::string::npos;
    size_t search = 0;
    for (;;)
    {
        begin = text.find("bool CreateLoginSession(", search);
        if (begin == std::string::npos)
        {
            break;
        }
        size_t lockpos = text.find("LoginSessionsLock.lock()", begin);
        size_t nextsig = text.find("bool CreateLoginSession(", begin + 10);
        if (lockpos != std::string::npos && (nextsig == std::string::npos || lockpos < nextsig))
        {
            break;
        }
        search = begin + 10;
    }
    size_t body_end = text.find("Config.BootInitTimeout + LoginSessionGraceTimeout", begin);
    if (body_end == std::string::npos)
    {
        body_end = text.size();
    }
    else
    {
        body_end += 80; // include the timeout expression itself in the body window
    }
    std::string body = begin == std::string::npos ? "" : text.substr(begin, body_end - begin);

    expect(begin != std::string::npos, "config.cpp contains CreateLoginSession()");
    expect(str_contains(body, "const int Result = forkpty(&LoginLeader, nullptr, nullptr, nullptr);"),
           "CreateLoginSession uses forkpty with the master fd in LoginLeader");
    expect(str_contains(body, "const pid_t LoginPid = Result;"),
           "CreateLoginSession captures the forkpty child pid (LoginPid)");
    expect(str_contains(body, "waitpid(LoginPid, &Status, WNOHANG) == LoginPid"),
           "waitpid() uses LoginPid (child pid), not LoginLeader");
    expect(!str_contains(body, "waitpid(LoginLeader, "),
           "waitpid() is never called with LoginLeader (the pty master fd)");
    expect(str_contains(body, "constexpr std::chrono::milliseconds LoginSessionGraceTimeout{60 * 1000};"),
           "grace constant LoginSessionGraceTimeout = 60s exists");
    expect(str_contains(body, "Config.BootInitTimeout + LoginSessionGraceTimeout.count()"),
           "timeout combines BootInitTimeout + grace window");
    expect(str_contains(text.substr(0, begin), "#include <sys/wait.h>"),
           "<sys/wait.h> is included");

    // Ordering inside the function: SIGCHLD restored to SIG_DFL before forkpty().
    size_t sigdfl = body.find("signal(SIGCHLD, SIG_DFL);");
    size_t forkpty = body.find("forkpty(&LoginLeader");
    expect(sigdfl != std::string::npos && forkpty != std::string::npos && sigdfl < forkpty,
           "signal(SIGCHLD, SIG_DFL) precedes forkpty() (no early auto-reap of login child)");
    size_t sigign = body.find("signal(SIGCHLD, SIG_IGN);");
    expect(sigdfl != std::string::npos && sigign != std::string::npos && sigdfl < sigign,
           "SIGCHLD disposition is restored (SIG_IGN) after the wait loop");
}

int main(int argc, char** argv)
{
    std::string configPath = argc > 1 ? argv[1] : "src/linux/init/config.cpp";

    printf("== decision logic: CURRENT (grace + waitpid(LoginPid) + SIG_DFL before forkpty) ==\n");
    for (auto& c : g_bootCases)
    {
        run(c, CreateLoginSession_Current, "current", c.expect_warn_current, c.expect_waited_current_max);
    }
    for (auto& c : g_edgeCases)
    {
        run(c, CreateLoginSession_Current, "current", c.expect_warn_current, c.expect_waited_current_max);
    }

    printf("\n== decision logic: LEGACY baseline (fixed BootInitTimeout) ==\n");
    for (auto& c : g_bootCases)
    {
        run(c, CreateLoginSession_Legacy, "legacy", c.expect_warn_legacy, -1);
    }

    printf("\n== regression locks: historical bug shapes must stay detectable ==\n");
    {
        // waitpid(fd) shape: login_exit_1 must NOT fail fast (status never collected) -> ~70s.
        Case c = {"bug_waitpid_on_fd", 7.0, -1.0, 10.0, 1, 0, false, true, -1, true};
        g_model = BootModel{c.req, c.act, c.child_exit, c.child_status, c.child_signal, c.unit_failed, false};
        g_now_s = c.req;
        g_log.clear();
        LoginSessions.clear();
        g_child_pid = 0;
        bool ret = CreateLoginSession_WaitpidOnFd(1000);
        double waited = g_now_s - c.req;
        if (g_child_pid)
        {
            if (g_pipe_write >= 0)
            {
                close(g_pipe_write);
            }
            waitpid(g_child_pid, nullptr, 0);
            g_child_pid = 0;
        }
        bool ok = !ret && waited > 65.0; // fail-fast dead: reported only at the timeout
        if (!ok) g_fail++;
        printf("%-22s %-10s waited=%5.1fs (expect >65s = fail-fast dead) %s\n",
               c.name, "bugshape", waited, ok ? "PASS" : "FAIL");
    }
    {
        // SIG_DFL-after-forkpty shape: child exits before SIG_DFL -> status auto-reaped
        // (waitpid -1/ECHILD) -> no fail-fast, full timeout.
        Case c = {"bug_sigdfl_after_fork", 7.0, -1.0, 0.0, 1, 0, false, true, -1, true};
        g_model = BootModel{c.req, c.act, c.child_exit, c.child_status, c.child_signal, c.unit_failed, false};
        g_now_s = c.req;
        g_log.clear();
        LoginSessions.clear();
        g_child_pid = 0;
        bool ret = CreateLoginSession_SigDflAfterFork(1000);
        double waited = g_now_s - c.req;
        if (g_child_pid)
        {
            if (g_pipe_write >= 0)
            {
                close(g_pipe_write);
            }
            waitpid(g_child_pid, nullptr, 0);
            g_child_pid = 0;
        }
        bool ok = !ret && waited > 65.0;
        if (!ok) g_fail++;
        printf("%-22s %-10s waited=%5.1fs (expect >65s = fail-fast dead) %s\n",
               c.name, "bugshape", waited, ok ? "PASS" : "FAIL");
    }
    // current shape on the same input must fail fast (< 5s).
    {
        Case c = {"bug_sigdfl_after_fork", 7.0, -1.0, 0.0, 1, 0, false, true, -1, true};
        g_model = BootModel{c.req, c.act, c.child_exit, c.child_status, c.child_signal, c.unit_failed, true};
        g_now_s = c.req;
        g_log.clear();
        LoginSessions.clear();
        g_child_pid = 0;
        bool ret = CreateLoginSession_Current(1000);
        double waited = g_now_s - c.req;
        if (g_child_pid)
        {
            if (g_pipe_write >= 0)
            {
                close(g_pipe_write);
            }
            waitpid(g_child_pid, nullptr, 0);
            g_child_pid = 0;
        }
        bool ok = !ret && waited < 5.0;
        if (!ok) g_fail++;
        printf("%-22s %-10s waited=%5.1fs (expect <5s = fail-fast live) %s\n",
               c.name, "current", waited, ok ? "PASS" : "FAIL");
    }

    printf("\n== structural assertions on %s ==\n", configPath.c_str());
    run_structural_tests(configPath);

    printf("\n%s (failures=%d)\n", g_fail ? "SOME CHECKS FAILED" : "ALL CHECKS PASSED", g_fail);
    return g_fail ? 1 : 0;
}
